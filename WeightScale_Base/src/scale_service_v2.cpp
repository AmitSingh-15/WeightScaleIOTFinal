#include "scale_service_v2.h"
#include "config/app_config.h"
#include <HX711.h>
#include <math.h>
#include <esp_task_wdt.h>
#include "devlog.h"

#define HX711_DOUT 48
#define HX711_SCK  47

static HX711 scale;

static scale_profile_t activeProfile =
{
    "DEFAULT",
    1.0f,
    2174.0,
    0.70f,           // ema_alpha — heavy machine, grams don't matter
    0.30f,           // hold_threshold — was 0.08, 300g tolerance for heavy scale
    500
};

/* Calibration profile (3-point linear regression result) */
static cal_profile_t activeCal = { "NONE", 500, 1.0f, 0.0f, false };

static float filtered_weight = 0;
static bool hold_state = false;
static volatile long last_valid_raw = 0;  /* cached tare-adjusted raw delta */
static long g_stable_raw_candidate = 0;
static unsigned long g_stable_raw_since = 0;

static TaskHandle_t scaleTaskHandle = NULL;

/* Filter reset flag — set by scale_service_reset_filter(), consumed in scale_task() */
static volatile bool g_filter_reset_pending = false;

/* Deferred tare request — set by scale_service_tare(), consumed in scale_task().
   The HX711 driver is bit-banged GPIO and is NOT thread-safe; calling
   scale.tare() from the UI thread while scale_task is mid-read corrupts
   the protocol. By queueing the request here, the actual tare runs on
   the same task that owns the HX711. */
static volatile bool g_tare_request_pending = false;
static volatile uint8_t g_tare_request_samples = 10;

/* Auto-zero state */
static bool auto_zero_enabled = true;
static const float AUTO_ZERO_THRESHOLD = 0.30f;   /* kg — was 0.05, heavy machine tolerance */
static const unsigned long AUTO_ZERO_STABLE_MS = 2000; /* 2 seconds stable */
static const unsigned long AUTO_ZERO_COOLDOWN_MS = 10000; /* 10s between zeros */
static const unsigned long RAW_STABLE_MS = 250; /* was 500 — settle faster */
static const float FAST_TRACK_STEP_KG = 3.0f; /* was 5.0 — snap sooner */
static const float MEDIUM_TRACK_STEP_KG = 0.5f; /* was 1.0 — use fast EMA for smaller changes */
static const float RETURN_ZERO_THRESHOLD_KG = 0.30f; /* match WEIGHT_NOISE_FLOOR_KG */
static const unsigned long RETURN_ZERO_MS = 500; /* was 2000 — snap to zero fast */
static unsigned long auto_zero_stable_since = 0;
static unsigned long auto_zero_last_tare = 0;
static bool auto_zero_was_loaded = false;  /* track if weight was on scale recently */
static unsigned long return_zero_since = 0;

/* HX711 status tracking */
static volatile hx711_status_t g_hx711_status = HX711_NO_SENSOR;
static unsigned long g_last_hx711_read_ms = 0;
static unsigned long g_scale_init_ms = 0;

/* HX711 STUCK detection (Req 6): raw unchanged >5s = stuck */
static long g_stuck_last_raw = 0;
static unsigned long g_stuck_raw_since = 0;

/* Periodic diagnostic logging */
static unsigned long g_last_diag_log_ms = 0;
static const unsigned long DIAG_LOG_INTERVAL_MS = 3000;  /* log every 3s */

static float ema(float prev, float input, float alpha)
{
    return (alpha * input) + ((1.0f - alpha) * prev);
}

static void scale_task(void *p)
{
    scale.begin(HX711_DOUT, HX711_SCK);

    /* Subscribe to WDT BEFORE the settle/tare phase. HX711 reads busy-wait
       on DOUT, so if the sensor is missing tare() blocks forever; we need
       to be in the WDT (and able to feed it) during init too. */
    esp_task_wdt_add(NULL);

    /* HX711 settle — feed WDT periodically since this is a 3s wait. */
    {
        unsigned long settle_deadline = millis() + 3000;
        while (millis() < settle_deadline) {
            esp_task_wdt_reset();
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    scale.set_scale(activeProfile.scale);

    /* No boot-time tare. Tare-on-boot captures whatever raw count is
       present at power-on as the new zero — if weight happens to be on
       the scale, the loaded reading becomes zero and the cal profile's
       slope/offset (which expect absolute raw counts) read incorrectly
       for every subsequent weight. Calibration captures absolute raws,
       so leaving HX711 OFFSET=0 is the correct reproducible baseline.
       Wait for the sensor to respond once (with timeout) so we surface
       NO_SENSOR cleanly when wiring is bad. */
    {
        unsigned long ready_deadline = millis() + 3000;
        bool sensor_ok = false;
        while (millis() < ready_deadline) {
            if (scale.is_ready()) {
                sensor_ok = true;
                break;
            }
            esp_task_wdt_reset();
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (!sensor_ok) {
            devlog_printf("[SCALE] HX711 not responding — entering no-sensor mode");
        }
    }

    g_scale_init_ms = millis();
    g_hx711_status = HX711_STABILIZING;

    const int SAMPLE_COUNT = 8;
    float samples[SAMPLE_COUNT];
    long raw_samples[SAMPLE_COUNT];
    int index = 0;
    bool buffer_full = false;

    float last_valid = 0;
    bool was_zero = true;  /* track zero→loaded transition for fast-track */

    int consecutive_fails = 0;
    uint8_t wdt_counter = 0;

    while (true)
    {
        /* Feed watchdog every ~10 iterations (~250ms) */
        if(++wdt_counter >= 10) {
            esp_task_wdt_reset();
            wdt_counter = 0;
        }
        /* Handle filter reset request from auto-zero calibration */
        if(g_filter_reset_pending) {
            g_filter_reset_pending = false;
            filtered_weight = 0.0f;
            last_valid = 0.0f;
            last_valid_raw = 0;
            g_stable_raw_candidate = 0;
            g_stable_raw_since = 0;
            return_zero_since = 0;
            was_zero = true;
            index = 0;
            buffer_full = false;
            memset(samples, 0, sizeof(samples));
            memset(raw_samples, 0, sizeof(raw_samples));
            consecutive_fails = 0;
        }

        /* Handle deferred tare request — owned by this task. */
        if(g_tare_request_pending) {
            g_tare_request_pending = false;
            uint8_t n = g_tare_request_samples;
            if(n < 1) n = 1;
            if(n > 50) n = 50;
            if(scale.wait_ready_timeout(500, 10)) {
                scale.tare(n);
                /* Reset filter state so display snaps to 0 immediately. */
                filtered_weight = 0.0f;
                last_valid = 0.0f;
                last_valid_raw = 0;
                g_stable_raw_candidate = 0;
                g_stable_raw_since = 0;
                return_zero_since = 0;
                was_zero = true;
                index = 0;
                buffer_full = false;
                memset(samples, 0, sizeof(samples));
                memset(raw_samples, 0, sizeof(raw_samples));
                consecutive_fails = 0;
                devlog_printf("[SCALE] Tare applied (deferred, %u samples)", (unsigned)n);
            } else {
                devlog_printf("[SCALE] Tare skipped — HX711 not responding");
            }
        }

        if (scale.is_ready())
        {
            /* Belt-and-suspenders: re-confirm readiness with a short timeout
               before calling get_value(). is_ready() can return true and the
               sensor disconnect a moment later, which would make the
               busy-wait inside read() spin until the WDT fires. */
            if(!scale.wait_ready_timeout(100, 5)) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }

            /* Read tare-adjusted raw counts with timeout guard.
               HX711 read can block if sensor disconnects mid-read. */
            unsigned long read_start = millis();
            long raw = scale.get_value(1);
            unsigned long read_elapsed = millis() - read_start;

            /* If read took >500ms, HX711 likely hung briefly — log and skip */
            if(read_elapsed > 500) {
                devlog_printf("[SCALE] SLOW read: %lums — possible HX711 issue", read_elapsed);
                esp_task_wdt_reset();  /* don't let WDT fire for a slow read */
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }

            g_last_hx711_read_ms = millis();

            /* Update status based on calibration and warmup */
            if (!activeCal.valid) {
                g_hx711_status = HX711_CAL_REQUIRED;
            } else if ((millis() - g_scale_init_ms) < HX711_WARMUP_MS) {
                g_hx711_status = HX711_STABILIZING;
            } else {
                g_hx711_status = HX711_READY;
            }

            /* === HX711 STUCK detection (Req 6) === */
            if (raw != g_stuck_last_raw) {
                g_stuck_last_raw = raw;
                g_stuck_raw_since = millis();
            } else if (g_stuck_raw_since > 0 &&
                       (millis() - g_stuck_raw_since) >= HX711_STUCK_TIMEOUT_MS) {
                if (g_hx711_status == HX711_READY) {
                    g_hx711_status = HX711_STUCK;
                    devlog_printf("[SCALE] HX711 STUCK — raw unchanged for %lums", HX711_STUCK_TIMEOUT_MS);
                }
            }

            float w;
            if(activeCal.valid) {
                w = activeCal.slope * (float)raw + activeCal.offset;
            } else {
                w = (float)raw / activeProfile.scale;
            }

            /* ===== REJECT ZERO-SPIKES =====
               If we have a valid last reading and this one drops to ~0,
               it's almost certainly a HX711 glitch — skip it. */
            if(last_valid > 1.0f && fabs(w) < 0.10f) {  /* heavy machine thresholds */
                consecutive_fails++;
                if(consecutive_fails < 3) {  /* was 5 — accept real removal faster */
                    devlog_printf("[SCALE] Zero-spike rejected: raw=%ld cal=%.3f last_valid=%.3f (fail %d/3)",
                                  raw, w, last_valid, consecutive_fails);
                    vTaskDelay(pdMS_TO_TICKS(20));
                    continue;
                }
                /* If 3+ consecutive "zeros", accept it as real (weight removed) */
                devlog_printf("[SCALE] Zero-spike accepted as real removal after %d consecutive", consecutive_fails);
            }
            consecutive_fails = 0;

            /* Clamp small values to zero — heavy machine, sub-100g is noise */
            if(w < 0.0f) w = 0.0f;
            if(w < 0.10f) {
                if(raw != 0 && w > 0.001f) {
                    devlog_printf("[SCALE] Clamped to zero: raw=%ld cal=%.4f kg (below 0.10 threshold)", raw, w);
                }
                w = 0.0f;
                raw = 0;
            }

            /* ===== STORE IN ROLLING BUFFER ===== */
            int slot = index;
            samples[slot] = w;
            raw_samples[slot] = raw;
            index++;

            if(index >= SAMPLE_COUNT)
            {
                index = 0;
                buffer_full = true;
            }

            /* ===== ONLY PROCESS WHEN BUFFER READY ===== */
            if(buffer_full)
            {
                /* ---------- TRIMMED AVERAGE ----------
                   Sort 8 samples, discard lowest 2 and highest 2,
                   average the middle 4 to reject outliers.        */
                float sorted[SAMPLE_COUNT];
                memcpy(sorted, samples, sizeof(samples));

                /* Simple insertion sort (8 elements) */
                for(int i = 1; i < SAMPLE_COUNT; i++) {
                    float key = sorted[i];
                    int j = i - 1;
                    while(j >= 0 && sorted[j] > key) {
                        sorted[j+1] = sorted[j];
                        j--;
                    }
                    sorted[j+1] = key;
                }

                /* Trim 2 from each end — average middle 4 */
                float sum = 0;
                const int trim = 2;
                for(int i = trim; i < SAMPLE_COUNT - trim; i++)
                    sum += sorted[i];
                float avg = sum / (SAMPLE_COUNT - 2 * trim);

                long raw_sorted[SAMPLE_COUNT];
                memcpy(raw_sorted, raw_samples, sizeof(raw_samples));

                for(int i = 1; i < SAMPLE_COUNT; i++) {
                    long key = raw_sorted[i];
                    int j = i - 1;
                    while(j >= 0 && raw_sorted[j] > key) {
                        raw_sorted[j + 1] = raw_sorted[j];
                        j--;
                    }
                    raw_sorted[j + 1] = key;
                }

                long raw_sum = 0;
                for(int i = trim; i < SAMPLE_COUNT - trim; i++)
                    raw_sum += raw_sorted[i];
                long avg_raw = raw_sum / (SAMPLE_COUNT - 2 * trim);

                /* Track zero→loaded transition based on how many buffer slots
                   are loaded — NOT just on the trimmed average. The trimmed
                   average can briefly read mid-range during the buffer ramp-up
                   (e.g. [80,80,80,0,0,0,0,0] → trimmed avg = 20 kg) which would
                   otherwise cause the just_loaded snap to fire on a transitional
                   value and produce a wrong reading. */
                int loaded_slots = 0;
                for(int i = 0; i < SAMPLE_COUNT; i++) {
                    if(samples[i] > 0.10f) loaded_slots++;
                }
                const int LOADED_SLOTS_THRESHOLD = 6;  /* 6 of 8 = stable load */
                const int EMPTY_SLOTS_THRESHOLD  = 2;  /* ≤2 loaded = stable empty */
                bool buffer_mostly_loaded = (loaded_slots >= LOADED_SLOTS_THRESHOLD);
                bool buffer_mostly_empty  = (loaded_slots <= EMPTY_SLOTS_THRESHOLD);

                bool is_loaded = buffer_mostly_loaded;
                bool just_loaded = (is_loaded && was_zero);
                if(is_loaded) was_zero = false;
                else if(buffer_mostly_empty) was_zero = true;
                /* Hysteresis zone (3-5 loaded slots): keep prior was_zero state */

                /* Are we mid-ramp on a step-on? Hold filtered_weight at 0 so the
                   app-level stability detector can't latch a transitional value. */
                bool in_load_transition = (was_zero && loaded_slots > 0 && !buffer_mostly_loaded);

                long raw_threshold = (long)(activeProfile.hold_threshold * activeProfile.scale);
                if(raw_threshold < 50) raw_threshold = 50;

                unsigned long now_ms = millis();
                if(labs(avg_raw - g_stable_raw_candidate) > raw_threshold) {
                    g_stable_raw_candidate = avg_raw;
                    g_stable_raw_since = now_ms;
                } else if(g_stable_raw_since != 0 &&
                          (now_ms - g_stable_raw_since) >= RAW_STABLE_MS) {
                    if(last_valid_raw != avg_raw) {
                        last_valid_raw = avg_raw;
                        devlog_printf("[SCALE] Raw stable: %ld (weight %.3f kg)",
                                      last_valid_raw, avg);
                    }
                }

                /* ---------- SPIKE REJECTION ---------- */
                /* Heavy machine: accept if within jitter OR a real change (>hold_threshold).
                   No dead zone — hold_threshold is 0.30 so anything that passes trimmed
                   average is either noise (<0.30) or real (>0.30). */
                last_valid = avg;

                if(in_load_transition) {
                    /* Ramping up — hold filter at 0 until buffer is mostly loaded.
                       This prevents app_controller from capturing a transitional value. */
                    filtered_weight = 0.0f;
                } else {
                    /* ---------- ADAPTIVE SMOOTH ---------- */
                    float filter_diff = fabsf(last_valid - filtered_weight);
                    if(just_loaded || filter_diff >= FAST_TRACK_STEP_KG) {
                        /* Zero→loaded or large jump: snap immediately to avoid
                           slow EMA convergence that causes inconsistent readings */
                        filtered_weight = last_valid;
                        if(just_loaded) {
                            devlog_printf("[SCALE] Fast-track: zero→loaded, snap to %.3f kg (loaded=%d/8)",
                                          last_valid, loaded_slots);
                        }
                    } else if(filter_diff >= MEDIUM_TRACK_STEP_KG) {
                        filtered_weight = ema(filtered_weight, last_valid, 0.85f);
                    } else {
                        filtered_weight = ema(
                            filtered_weight,
                            last_valid,
                            activeProfile.ema_alpha
                        );
                    }
                }

                /* ---------- PERIODIC DIAGNOSTIC LOG ---------- */
                if((now_ms - g_last_diag_log_ms) >= DIAG_LOG_INTERVAL_MS) {
                    g_last_diag_log_ms = now_ms;
                    devlog_printf("[SCALE] raw=%ld cal=%.3f filt=%.3f kg (status=%d)",
                                  avg_raw, avg, filtered_weight, (int)g_hx711_status);
                }

                /* ---------- AUTO-ZERO ---------- */
                if(filtered_weight <= RETURN_ZERO_THRESHOLD_KG) {
                    if(return_zero_since == 0) {
                        return_zero_since = now_ms;
                    } else if((now_ms - return_zero_since) >= RETURN_ZERO_MS) {
                        if(filtered_weight > 0.01f) {
                            devlog_printf("[SCALE] Return-to-zero: was %.3f kg (raw=%ld), below %.2f for %lums",
                                          filtered_weight, avg_raw, RETURN_ZERO_THRESHOLD_KG, RETURN_ZERO_MS);
                        }
                        filtered_weight = 0.0f;
                        last_valid = 0.0f;
                        last_valid_raw = 0;
                        was_zero = true;
                    }
                } else {
                    return_zero_since = 0;
                }

                /* Hardware-tare auto-zero is only safe when no calibration
                   profile is active. With a cal profile, scale.tare() shifts
                   the HX711 baseline but doesn't update the cal slope/offset,
                   which breaks the regression — readings get clamped to 0.
                   Cal-aware auto-zero is handled by app_controller via
                   UI_EVT_AUTO_ZERO (which adjusts the cal offset instead). */
                if(auto_zero_enabled && !activeCal.valid)
                {
                    float abs_wt = fabs(filtered_weight);
                    if(abs_wt > 0.5f) {
                        auto_zero_was_loaded = true;
                        auto_zero_stable_since = 0;
                    }
                    else if(abs_wt < AUTO_ZERO_THRESHOLD) {
                        unsigned long now = millis();
                        if(auto_zero_stable_since == 0)
                            auto_zero_stable_since = now;

                        if(auto_zero_was_loaded &&
                           (now - auto_zero_stable_since) >= AUTO_ZERO_STABLE_MS &&
                           (now - auto_zero_last_tare) >= AUTO_ZERO_COOLDOWN_MS)
                        {
                            scale.tare(10);
                            filtered_weight = 0.0f;
                            last_valid = 0.0f;
                            last_valid_raw = 0;
                            g_stable_raw_candidate = 0;
                            g_stable_raw_since = 0;
                            return_zero_since = 0;
                            was_zero = true;
                            auto_zero_last_tare = now;
                            auto_zero_was_loaded = false;
                            auto_zero_stable_since = 0;
                            devlog_printf("[SCALE] Auto-zero applied (uncalibrated)");
                        }
                    } else {
                        auto_zero_stable_since = 0;
                    }
                }
            }
        }
        else
        {
            /* HX711 not ready — check for no-sensor timeout */
            if (g_last_hx711_read_ms > 0 &&
                (millis() - g_last_hx711_read_ms) > HX711_NO_DATA_TIMEOUT_MS) {
                g_hx711_status = HX711_NO_SENSOR;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(25));  /* was 40 — faster sampling loop */
    }
}

void scale_service_init()
{
    // Delay scale task startup so LVGL + RGB panel fully stabilize
    xTaskCreatePinnedToCore(
        scale_task,
        "scaleTask",
        SCALE_TASK_STACK_SIZE,
        NULL,
        SCALE_TASK_PRIORITY,
        &scaleTaskHandle,
        SCALE_TASK_CORE
    );
}


void scale_service_set_profile(const scale_profile_t *profile)
{
    if (!profile) return;

    activeProfile = *profile;
    scale.set_scale(activeProfile.scale);

    filtered_weight = 0;
    hold_state = false;
}

float scale_service_get_weight()
{
    return filtered_weight;
}

bool scale_service_is_hold()
{
    return hold_state;
}

void scale_service_tare()
{
    /* Defer the actual tare to scale_task. Calling scale.tare() from
       another thread races with scale.get_value() on scale_task and
       corrupts the HX711 protocol. */
    g_tare_request_samples = 10;
    g_tare_request_pending = true;
}

void scale_service_reset_filter(void)
{
    g_filter_reset_pending = true;
}

long scale_service_get_raw()
{
    return last_valid_raw;
}

const scale_profile_t* scale_service_get_profile()
{
    return &activeProfile;
}

void scale_service_suspend(void)
{
    if(!scaleTaskHandle) return;

    /* Drop any priority boost before suspending so the boost flag
       doesn't outlive the read window if the user navigates away
       with weight still on the scale. */
    vTaskPrioritySet(scaleTaskHandle, (UBaseType_t)SCALE_TASK_PRIORITY);

    /* Idempotent: only delete if the task is currently subscribed.
       During the early init window the task may not yet be added. */
    if (esp_task_wdt_status(scaleTaskHandle) == ESP_OK) {
        esp_task_wdt_delete(scaleTaskHandle);
    }

    if (eTaskGetState(scaleTaskHandle) != eSuspended) {
        vTaskSuspend(scaleTaskHandle);
    }
}

void scale_service_resume(void)
{
    if(!scaleTaskHandle) return;

    if (eTaskGetState(scaleTaskHandle) == eSuspended) {
        vTaskResume(scaleTaskHandle);
    }

    /* Idempotent: only add if not already subscribed. restore_home_screen()
       is called from paths that didn't suspend (e.g. WiFi list → home). */
    if (esp_task_wdt_status(scaleTaskHandle) != ESP_OK) {
        esp_task_wdt_add(scaleTaskHandle);
    }
}

void scale_service_set_priority_high(bool high)
{
    if(!scaleTaskHandle) return;
    /* Boost to WiFi/OTA's level (round-robin peer) — NOT above it.
       Going above WiFi puts the scale at prio 4, but LVGL renders on
       Core 1 at prio 2 and the Arduino loop runs at prio 1; if the
       scale is held boosted (e.g. while waiting for weight removal)
       LVGL gets starved and the UI freezes. Peer scheduling with WiFi
       is enough — combined with wifi_ota_task quiet mode, the scale
       gets effectively uncontested CPU during the read window. */
    UBaseType_t target = high
        ? (UBaseType_t)WIFI_OTA_TASK_PRIORITY
        : (UBaseType_t)SCALE_TASK_PRIORITY;
    vTaskPrioritySet(scaleTaskHandle, target);
}

void scale_service_enable_auto_zero(bool enable)
{
    auto_zero_enabled = enable;
    if(enable) {
        auto_zero_stable_since = 0;
        auto_zero_was_loaded = false;
    }
}

bool scale_service_auto_zero_active(void)
{
    return auto_zero_enabled;
}

long scale_service_get_raw_avg(int samples)
{
    if(samples < 1) samples = 1;
    if(samples > 50) samples = 50;

    long total = 0;
    for(int i = 0; i < samples; i++) {
        total += last_valid_raw;
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    return total / samples;
}

void scale_service_set_cal_profile(const cal_profile_t *cp)
{
    if(!cp) return;
    activeCal = *cp;
    devlog_printf("[SCALE] Cal profile set: %s slope=%.6f offset=%.2f valid=%d",
                  cp->name, cp->slope, cp->offset, cp->valid);
}

const cal_profile_t* scale_service_get_cal_profile(void)
{
    return &activeCal;
}

hx711_status_t scale_service_get_status(void)
{
    return g_hx711_status;
}

bool scale_service_should_add_item(float *stable_weight)
{
    static float last_weight = 0.0f;
    static unsigned long stable_start = 0;
    static bool captured = false;

    float w = scale_service_get_weight();

    if(fabs(w - last_weight) < WEIGHT_STABILITY_KG)
    {
        if(stable_start == 0)
            stable_start = millis();

        if(!captured && (millis() - stable_start > WEIGHT_STABILITY_MS))
        {
            if(w > WEIGHT_NOISE_FLOOR_KG)
            {
                *stable_weight = w;
                captured = true;
                return true;
            }
        }
    }
    else
    {
        stable_start = 0;
        captured = false;
    }

    last_weight = w;
    return false;
}
