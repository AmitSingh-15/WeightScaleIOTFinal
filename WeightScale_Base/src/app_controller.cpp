#include "app/app_controller.h"
#include "config/app_config.h"  // Ensure app_config.h is included first
#include "system_state.h"
#include "ui_events.h"
#include "devlog.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <Preferences.h>

/* ========================================================
   SERVICE INCLUDES - Conditionally compiled based on app_config.h
   ======================================================== */

// Always available
#include "scale_service_v2.h"
#include "invoice_session_service.h"
#include "storage_service.h"
#include "time_service.h"
#include "ui_styles.h"

// Screen includes for UI event handling
#include "home_screen.h"
#include "settings_screen.h"
#include "history_screen.h"
#include "calibration_screen.h"
#include "calibration_wizard_screen.h"

// Conditionally available based on app_config.h
#if ENABLE_WIFI_SERVICE
  #include "wifi_service.h"
  #include "wifi_ota_task.h"
  #include "wifi_list_screen.h"
  #include "ota_service.h"
#endif

#if ENABLE_USB_NET_BACKUP
  #include "usb_net_service.h"
#endif

#if ENABLE_LOCAL_SYNC_SERVER
  #include "local_sync_server.h"
#endif

#if ENABLE_OTA_UPDATES
  #include "ota_update_popup.h"
#endif

#if ENABLE_CLOUD_SYNC
  #include "sync_service.h"
#endif

/* ========================================================
   REGISTERED CALLBACKS - UI registers these
   ======================================================== */

static ui_sync_status_cb_t g_sync_status_cb = NULL;
static ui_weight_update_cb_t g_weight_update_cb = NULL;
static ui_calibration_cb_t g_calibration_cb = NULL;
static ui_invoice_cb_t g_invoice_cb = NULL;
static ui_device_name_cb_t g_device_name_cb = NULL;

/* ========================================================
   INTERNAL STATE
   ======================================================== */

static bool g_initialized = false;
static float g_last_weight = 0.0f;
static bool g_wifi_safe = true;       // false when crash loop detected
static bool g_crash_counter_cleared = false;
static unsigned long g_last_midnight_check_ms = 0;

/* ===== MANUAL WEIGHT OFFSET ===== */
static float g_manual_offset = 0.0f;   // +/- kg added to non-zero readings

/* ===== TEMPORARY SOFT ZERO (tare) =====
   Set by the home-screen SET ZERO button: the reading captured at press time
   is subtracted from every later reading so the display reads 0 and only added
   weight shows. Deliberately RAM-only (never written to storage) — a reboot
   resets it to 0, restoring the original calibrated weight, so re-zeroing after
   a restart requires pressing SET ZERO again. */
static float g_soft_zero_offset = 0.0f;

static float normalize_weight_for_ui_and_items(float weight)
{
    if (weight < WEIGHT_NOISE_FLOOR_KG) return 0.0f;
    /* Round UP to the next 0.1 kg (100 g) step (e.g. 5.01-5.10 -> 5.1).
       The small epsilon keeps values sitting exactly on a boundary (e.g. 5.0)
       from being pushed up to the next step by float representation error. */
    return ceilf(weight / WEIGHT_SNAP_STEP_KG - 0.0001f) * WEIGHT_SNAP_STEP_KG;
}

/* ===== DISPLAY STABILITY (anti-flicker hold) =====
   The 100 g snapped reading can toggle between adjacent steps when a load
   sits near a boundary. Hold the shown value steady: a small step change must
   persist for WEIGHT_DISPLAY_STABLE_MS before the display follows it, while a
   large change (new load) or a return to zero updates immediately so the scale
   still feels responsive. Returns the value that should actually be shown. */
static float g_display_weight = 0.0f;         /* value currently shown */
static float g_display_candidate = 0.0f;      /* pending value under debounce */
static unsigned long g_display_cand_since = 0;

static float stabilize_display_weight(float w)
{
    /* Zeroing and large jumps bypass the hold for responsiveness. */
    if (w == 0.0f || fabsf(w - g_display_weight) >= WEIGHT_DISPLAY_JUMP_KG) {
        g_display_weight = w;
        g_display_candidate = w;
        g_display_cand_since = 0;
        return g_display_weight;
    }
    if (w != g_display_weight) {
        /* Small step away from the shown value — require it to hold. */
        if (w != g_display_candidate) {
            g_display_candidate = w;
            g_display_cand_since = millis();
        } else if (g_display_cand_since != 0 &&
                   (millis() - g_display_cand_since) >= WEIGHT_DISPLAY_STABLE_MS) {
            g_display_weight = w;
            g_display_cand_since = 0;
        }
    } else {
        /* Reading settled back onto the shown value — cancel any pending move. */
        g_display_candidate = w;
        g_display_cand_since = 0;
    }
    return g_display_weight;
}

/* ===== TEST MODE ===== */
static bool g_test_mode = false;
static unsigned long g_test_weight_ms = 0;
static float g_test_weight_val = 0.0f;

/* ===== STABILITY DETECTION STATE ===== */
typedef enum {
    WEIGHT_WAIT_FOR_LOAD = 0,
    WEIGHT_WAIT_FOR_STABLE,
    WEIGHT_PENDING_COMMIT,        /* Stable weight captured; commit on removal */
    WEIGHT_WAIT_FOR_REMOVE        /* Manual save path: already committed */
} weight_flow_state_t;

static weight_flow_state_t g_weight_flow_state = WEIGHT_WAIT_FOR_LOAD;
static float g_stable_weight = 0.0f;
static unsigned long g_stable_start = 0;
static float g_last_stable_snap = 0.0f;  /* last snapped value during stability window */
static float g_peak_weight = 0.0f;       /* highest weight seen during current placement */
static float g_pending_commit_weight = 0.0f;

/* Load arming: after every removal (or boot), the scale must report a
   stable zero for ZERO_STABLE_MS before the next load can be accepted.
   This prevents averaging artefacts when a user places a new item too
   quickly after removing the previous one — the rolling buffer in the
   scale service still contains stale samples in that window. While
   unarmed, weight readings are suppressed (display shows 0) and load
   detection is blocked. */
static bool g_load_armed = false;
static unsigned long g_zero_stable_since = 0;
static const unsigned long ZERO_STABLE_MS = 2000;

/* Forward declaration */
static void app_controller_notify_invoice_update(void);
static void app_controller_restore_home_screen(void);
static void app_controller_run_midnight_clear_check(void);
static void show_edit_qty_popup(uint8_t idx);

#if ENABLE_WIFI_SERVICE
static bool g_wifi_connected = false;

typedef enum {
    WIFI_STATE_IDLE,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
    WIFI_STATE_STABLE,
    WIFI_STATE_FAILED
} wifi_state_ex_t;

static wifi_state_ex_t g_wifi_state = WIFI_STATE_IDLE;
static unsigned long g_wifi_connected_time = 0;
static bool g_wifi_state_changed = false;
static QueueHandle_t g_wifi_state_queue = NULL;

static void app_controller_apply_wifi_state(wifi_state_t state)
{
    g_wifi_connected = (state == WIFI_CONNECTED);

    if(state == WIFI_CONNECTED) {
        g_wifi_state = WIFI_STATE_CONNECTED;
        g_wifi_connected_time = millis();
        time_service_request_ntp_sync();
    }
    else if(state == WIFI_CONNECTING) {
        g_wifi_state = WIFI_STATE_CONNECTING;
    }
    else {
        g_wifi_state = WIFI_STATE_FAILED;
    }

    g_wifi_state_changed = true;
}

static wifi_state_t app_controller_current_wifi_service_state(void)
{
    if (g_wifi_connected) return WIFI_CONNECTED;
    if (g_wifi_state == WIFI_STATE_CONNECTING) return WIFI_CONNECTING;
    return WIFI_DISCONNECTED;
}

static const char *app_controller_wifi_status_text(void)
{
    if (g_wifi_connected) return "Online";
    if (g_wifi_state == WIFI_STATE_CONNECTING) return "Connecting...";
    return "Offline";
}
#endif

/* ========================================================
   INITIALIZATION
   ======================================================== */

void app_controller_init(void)
{
    if (g_initialized) {
        devlog_printf("[CTRL] Already initialized");
        return;
    }

    devlog_printf("[CTRL] Initializing app controller");

    /* Capture-priority flags must start clean — at idle (showing zero on
       home, no item being added) WiFi/sync run normally. Flags only flip
       while a real load is on the scale. */
    scale_service_set_priority_high(false);
#if ENABLE_WIFI_SERVICE
    wifi_ota_task_set_quiet_mode(false);
#endif

    system_state_transition(SYS_INIT);

    /* ===== CRASH LOOP PROTECTION ===== */
    {
        Preferences boot_prefs;
        boot_prefs.begin("boot", false);

        esp_reset_reason_t reason = esp_reset_reason();

        /* Check for user-initiated restart flag (set before ESP.restart).
           On ESP32-P4, ESP.restart() produces rst:0xc (SW_CPU_RESET) which
           esp_reset_reason() does NOT classify as ESP_RST_SW, so we use
           a persistent flag instead. */
        bool clean_restart = boot_prefs.getBool("clean", false);
        if (clean_restart) {
            boot_prefs.putBool("clean", false);  /* consume the flag */
        }

        /* Only count abnormal resets (WDT, panic, brownout, etc.)
           Intentional restarts (ESP.restart) and power-on don't count. */
        if (reason == ESP_RST_POWERON || clean_restart) {
            /* Fresh power-on or user-initiated restart — reset counter */
            boot_prefs.putUChar("crashes", 0);
            devlog_printf("[CTRL] Boot reason: %s — crash counter reset",
                          reason == ESP_RST_POWERON ? "POWERON" : "CLEAN_RESTART");
        } else {
            /* Abnormal reset (PANIC, TASK_WDT, INT_WDT, BROWNOUT, etc.) */
            uint8_t crash_count = boot_prefs.getUChar("crashes", 0);
            crash_count++;
            boot_prefs.putUChar("crashes", crash_count);
            devlog_printf("[CTRL] Boot crash counter: %d (reason: %d, threshold: %d)",
                          crash_count, (int)reason, CRASH_LOOP_MAX_BOOTS);
            if (crash_count > CRASH_LOOP_MAX_BOOTS) {
                g_wifi_safe = false;
                system_state_transition(SYS_RECOVERY);
                devlog_printf("[CTRL] Crash loop detected (%d crashes). WiFi DISABLED.", crash_count);
                devlog_printf("[CTRL] Power-cycle the device to re-enable WiFi.");
            }
        }
        boot_prefs.end();
    }

    // Always init these services
    storage_service_init();     // Must be first — other services load from NVS
    time_service_init();
    scale_service_init();
    devlog_printf("[CTRL] ✓ Scale service initialized");

    /* Load saved calibration profile */
    {
        int cal_idx = storage_load_active_cal_index();
        if(cal_idx >= 0) {
            cal_profile_t cp;
            if(storage_load_cal_profile(cal_idx, &cp)) {
                scale_service_set_cal_profile(&cp);
                devlog_printf("[CTRL] ✓ Cal profile %d loaded: %s", cal_idx, cp.name);
            }
        }
    }

    invoice_session_init();
    invoice_service_init();
    devlog_printf("[CTRL] \u2713 Invoice service initialized (invoice #%lu)",
                  invoice_service_current_id());
    /* Load manual weight offset */
    g_manual_offset = storage_load_offset();
    if (g_manual_offset != 0.0f)
        devlog_printf("[CTRL] Manual offset loaded: %.2f kg", g_manual_offset);
#if ENABLE_WIFI_SERVICE
    if (g_wifi_safe) {
        if(!g_wifi_state_queue) {
            g_wifi_state_queue = xQueueCreate(1, sizeof(wifi_state_t));
            if(!g_wifi_state_queue) {
                devlog_printf("[CTRL] WARNING: WiFi state queue allocation failed");
            }
        }

        devlog_printf("[CTRL] Heap before WiFi: %lu free, %lu largest",
                      (unsigned long)esp_get_free_heap_size(),
                      (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        /* ⭐ NEW: Initialize Core 1 WiFi/OTA task instead of direct WiFi service */
        wifi_ota_task_init();
        devlog_printf("[CTRL] Heap after WiFi task: %lu free, %lu largest",
                      (unsigned long)esp_get_free_heap_size(),
                      (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        // Register our internal WiFi callback
        wifi_ota_task_register_state_callback([](wifi_state_t state) {
            /* CRITICAL: This runs on Core 1. Queue the state for Core 0;
               Core 0 owns controller state and all UI updates. */
            if(g_wifi_state_queue) {
                xQueueOverwrite(g_wifi_state_queue, &state);
            }
            /* Online if Wi-Fi is up OR the USB backup is carrying internet.
               Show "Connecting..." only while Wi-Fi is mid-connect and nothing
               else is online. */
            const char *status = net_is_online() ? "Online" :
                                 state == WIFI_CONNECTING ? "Connecting..." : "Offline";
            home_screen_post_sync_status(status);

            devlog_printf("[CTRL] Connectivity: %s (wifi_state=%d)", status, (int)state);
        });

        devlog_printf("[CTRL] ✓ WiFi task initialized on Core 1");
    } else {
        devlog_printf("[CTRL] ⊘ WiFi skipped (crash loop protection)");
        if (g_sync_status_cb) g_sync_status_cb("Safe Mode");
    }
#else
    devlog_printf("[CTRL] ⊘ WiFi service DISABLED (app_config.h)");
#endif

#if ENABLE_USB_NET_BACKUP
    /* USB data-mule backup is OFF by default and opt-in per device via Settings.
       The USB-NCM (TinyUSB/dwc2) stack permanently reserves DMA-capable internal
       RAM that the Wi-Fi TLS/hardware-AES path needs for OTA + cloud sync, so we
       only bring it up on Wi-Fi-less units where the laptop MFA service syncs
       over USB. The flag is read once here at boot (toggling it needs a restart). */
    if (storage_load_usb_backup_enabled()) {
        usb_net_service_init();
        devlog_printf("[CTRL] ✓ USB net backup initialized (enabled in Settings)");
#if ENABLE_LOCAL_SYNC_SERVER
        /* Host-mediated sync: serve pending records over the local USB link so the
           laptop's MFA service can upload them — no device internet/TLS needed. */
        local_sync_server_init();
        devlog_printf("[CTRL] ✓ Local sync server initialized");
#endif
    } else {
        devlog_printf("[CTRL] ⊘ USB backup OFF (enable in Settings) — DMA kept free for Wi-Fi TLS/OTA");
    }
#endif

#if ENABLE_OTA_UPDATES
    if (g_wifi_safe) {
        ota_service_init();
        devlog_printf("[CTRL] \u2713 OTA service initialized");

        /* Show firmware version on home screen */
        String ver = ota_service_stored_version();
        if(ver.length() == 0) ver = ota_service_current_version();
        home_screen_set_version(ver.c_str());

        /* Update-popup user actions: route through wifi/ota task on Core 1. */
        ota_update_popup_register_callback([](int evt) {
            switch (evt) {
                case OTA_POPUP_INSTALL:
                    devlog_printf("[CTRL] OTA popup -> INSTALL");
                    /* Reuse the existing OTA_CHECK path; it re-fetches the
                       version (cheap) and proceeds to install since we know
                       a pending update exists. Runs under safe mode. */
#if ENABLE_WIFI_SERVICE
                    wifi_ota_task_enqueue(WIFI_TASK_CMD_OTA_CHECK, NULL, 0);
#endif
                    break;
                case OTA_POPUP_POSTPONE:
                    devlog_printf("[CTRL] OTA popup -> POSTPONE 24h");
                    ota_service_postpone();
                    break;
                case OTA_POPUP_SKIP:
                    devlog_printf("[CTRL] OTA popup -> SKIP version");
                    ota_service_skip_version(ota_service_pending_version());
                    break;
            }
        });
    }
#endif

#if ENABLE_CLOUD_SYNC
    if (g_wifi_safe) {
        devlog_printf("[CTRL] Heap before Sync init: %lu free, %lu internal",
                      (unsigned long)esp_get_free_heap_size(),
                      (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        sync_service_init();
        devlog_printf("[CTRL] \u2713 Sync service initialized");
    }
#endif

    /* Load device name from NVS and display on home screen */
    {
        char dev_name[64] = {0};
        if(storage_load_device_name(dev_name, sizeof(dev_name))) {
            home_screen_set_device(dev_name);
            devlog_printf("[CTRL] Device name loaded: %s", dev_name);
        }
    }

    /* Apply stored display theme (light/dark) */
    if(storage_load_light_mode())
        ui_styles_set_theme(true);

    devlog_printf("[CTRL] All services initialized");
    g_initialized = true;

    // Transition to IDLE if not in RECOVERY mode
    if (system_state_get() != SYS_RECOVERY) {
        system_state_transition(SYS_IDLE);
    }
}

/* ========================================================
   MAIN LOOP - call from loop()
   ======================================================== */

void app_controller_loop(void)
{
    if (!g_initialized) return;
#if ENABLE_WIFI_SERVICE
    {
        wifi_state_t queued_state;
        while(g_wifi_state_queue &&
              xQueueReceive(g_wifi_state_queue, &queued_state, 0) == pdTRUE) {
            devlog_printf("[CTRL] WiFi queued state -> %s",
                          queued_state == WIFI_CONNECTED ? "Online" :
                          queued_state == WIFI_CONNECTING ? "Connecting..." : "Offline");
            app_controller_apply_wifi_state(queued_state);
        }

        wifi_state_t polled_state = wifi_service_state();
        if(polled_state != app_controller_current_wifi_service_state()) {
            devlog_printf("[CTRL] WiFi polled state -> %s",
                          polled_state == WIFI_CONNECTED ? "Online" :
                          polled_state == WIFI_CONNECTING ? "Connecting..." : "Offline");
            app_controller_apply_wifi_state(polled_state);
        }
    }
#endif
    // ===== WIFI STABILITY CHECK =====
    if (g_wifi_state == WIFI_STATE_CONNECTED) {
        if (millis() - g_wifi_connected_time > WIFI_STABLE_AFTER_MS) {
            g_wifi_state = WIFI_STATE_STABLE;
            devlog_printf("[WIFI] Connection STABLE");
        }
    }

    /* ===== WIFI STATE → UI UPDATE (Req 8: Core 0 only) ===== */
    {
        static char last_status[16] = "";
        const char *status = app_controller_wifi_status_text();
        bool changed = g_wifi_state_changed || strcmp(last_status, status) != 0;
        g_wifi_state_changed = false;
        if (changed) {
            snprintf(last_status, sizeof(last_status), "%s", status);
            devlog_printf("[CTRL] WiFi UI status -> %s", status);
        }
        if (changed) {
            home_screen_set_sync_status(status);
            if (g_sync_status_cb) g_sync_status_cb(status);
        }
    }
#if ENABLE_LOCAL_SYNC_SERVER
    /* ===== "PC Sync" badge: laptop MFA service actively pulling over USB ===== */
    {
        static unsigned long last_host_check = 0;
        static int last_host_connected = -1;
        if (millis() - last_host_check > 2000) {
            last_host_check = millis();
            int connected = local_sync_server_host_connected() ? 1 : 0;
            if (connected != last_host_connected) {
                last_host_connected = connected;
                home_screen_set_host_sync(connected != 0);
                devlog_printf("[CTRL] MFA host sync %s", connected ? "CONNECTED" : "idle");
            }
        }
    }
#endif

    /* Clear crash counter after stable running */
    if (!g_crash_counter_cleared && millis() > CRASH_COUNTER_CLEAR_MS) {
        g_crash_counter_cleared = true;
        Preferences boot_prefs;
        boot_prefs.begin("boot", false);
        boot_prefs.putUChar("crashes", 0);
        boot_prefs.end();
        devlog_printf("[CTRL] Crash counter cleared (stable boot)");
    }

#if ENABLE_OTA_UPDATES
    /* ===== OTA: mark running image valid after uptime threshold =====
       Cancels the rollback that the bootloader would trigger on next reboot
       if this image looked unstable. Called once per boot. */
    {
        static bool ota_mark_valid_done = false;
        if (!ota_mark_valid_done && millis() > OTA_MARK_VALID_UPTIME_MS) {
            ota_mark_valid_done = true;
            ota_service_mark_running_valid();
        }
    }

    /* ===== OTA: surface pending-update popup when idle =====
       Background task in wifi_ota_task already populated the pending state.
       We just gate on idle: no items in current invoice, no weight on the
       platform, no OTA running, and popup not already visible. */
    {
        static unsigned long last_ota_popup_check_ms = 0;
        if ((millis() - last_ota_popup_check_ms) > OTA_IDLE_POPUP_POLL_MS) {
            last_ota_popup_check_ms = millis();

            if (ota_service_has_pending_update() &&
                !ota_update_popup_is_visible() &&
                !ota_service_is_busy() &&
#if ENABLE_WIFI_SERVICE
                !wifi_ota_task_is_ota_active() &&
#endif
                invoice_session_count() == 0 &&
                scale_service_get_weight() < OTA_IDLE_WEIGHT_THRESHOLD)
            {
                String cur = ota_service_stored_version();
                if (cur.length() == 0) cur = ota_service_current_version();
                String pend = ota_service_pending_version();
#if OTA_AUTO_INSTALL && ENABLE_WIFI_SERVICE
                /* Machine idle (no items, nothing on the platform) and WiFi up:
                   download + install the pending update silently. The worker
                   enters OTA safe mode, so the display freezes on the current
                   frame until the device reboots into the new image. */
                devlog_printf("[CTRL] Idle + pending update -> auto-installing %s -> %s",
                              cur.c_str(), pend.c_str());
                home_screen_set_sync_status(LV_SYMBOL_DOWNLOAD " Updating...");
                wifi_ota_task_enqueue(WIFI_TASK_CMD_OTA_CHECK, NULL, 0);
#else
                devlog_printf("[CTRL] Showing OTA popup: %s -> %s",
                              cur.c_str(), pend.c_str());
                ota_update_popup_show(cur, pend);
#endif
            }
        }
    }
#endif

    /* ===== HEAP MONITORING ===== */
    {
        static unsigned long last_heap_check = 0;
        if (millis() - last_heap_check > HEAP_CHECK_INTERVAL_MS) {
            last_heap_check = millis();
            size_t free_heap = esp_get_free_heap_size();
            size_t largest_block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
            devlog_printf("[HEAP] Free: %u bytes, Largest block: %u bytes",
                          (unsigned)free_heap, (unsigned)largest_block);
            if (free_heap < HEAP_LOW_THRESHOLD_BYTES) {
                devlog_printf("[HEAP] WARNING: Low memory! (%u bytes free)", (unsigned)free_heap);
            }
        }
    }

    /* ===== SYNC: Runs on Core 1 via wifi_ota_task (Req 2) ===== */
    /* REMOVED: sync_service_loop() — now auto-scheduled in wifi_ota_worker_task */
    /* ⭐ REMOVED: wifi_service_loop() — now runs on Core 1 task */

    app_controller_run_midnight_clear_check();

    /* ===== HX711 SENSOR STATUS UPDATE (every 2s) ===== */
    {
        static unsigned long last_status_update = 0;
        static hx711_status_t last_sensor_st = (hx711_status_t)-1;
        if (millis() - last_status_update > 2000) {
            last_status_update = millis();
            hx711_status_t st = scale_service_get_status();
            if (st != last_sensor_st) {
                last_sensor_st = st;
                switch (st) {
                case HX711_READY:
                    home_screen_set_sensor_status(LV_SYMBOL_OK " Sensor: Ready", false);
                    break;
                case HX711_STABILIZING:
                    home_screen_set_sensor_status(LV_SYMBOL_REFRESH " Sensor: Stabilizing...", false);
                    break;
                case HX711_NO_SENSOR:
                    home_screen_set_sensor_status(LV_SYMBOL_WARNING " Sensor: Not detected!", true);
                    break;
                case HX711_CAL_REQUIRED:
                    home_screen_set_sensor_status(LV_SYMBOL_WARNING " Sensor: Calibration needed", true);
                    break;
                case HX711_STUCK:
                    home_screen_set_sensor_status(LV_SYMBOL_WARNING " Sensor: STUCK!", true);
                    break;
                }
            }
        }
    }

    if (g_test_mode) {
        /* Phased cycle that exercises the full flow:
             [ZERO 3s] → arm → [HELD 5s] → stable → pending → [ZERO 3s] → commit
           Random new target weight (5..20 kg) for each HELD phase. */
        static unsigned long phase_start_ms = 0;
        static bool in_held_phase = false;
        const unsigned long ZERO_PHASE_MS = 3000;
        const unsigned long HELD_PHASE_MS = 5000;

        unsigned long now = millis();
        if (phase_start_ms == 0) {
            phase_start_ms = now;
            in_held_phase = false;
            g_test_weight_val = 0.0f;
        }

        unsigned long phase_ms = in_held_phase ? HELD_PHASE_MS : ZERO_PHASE_MS;
        if ((now - phase_start_ms) >= phase_ms) {
            phase_start_ms = now;
            in_held_phase = !in_held_phase;
            if (in_held_phase) {
                /* New random target between 5.00 and 20.00 kg */
                uint32_t r = esp_random() % 1500U;
                g_test_weight_val = 5.0f + (float)r / 100.0f;
            } else {
                g_test_weight_val = 0.0f;
            }
        }
    }

    // ===== AUTO ADD ITEM LOGIC =====
    float w = g_test_mode ? g_test_weight_val : scale_service_get_weight();
    /* Apply the temporary soft-zero (tare) first, on the real scale reading. */
    if (!g_test_mode && g_soft_zero_offset != 0.0f) {
        w -= g_soft_zero_offset;
        if (w < 0.0f) w = 0.0f;
    }
    if (w > 0.001f && g_manual_offset != 0.0f) {
        w += g_manual_offset;
        if (w < 0.0f) w = 0.0f;
    }
    w = normalize_weight_for_ui_and_items(w);

    /* ===== ZERO-STABLE ARMING =====
       After every removal (and at boot), the scale's rolling buffer needs
       time to flush stale samples. Until we've seen a near-zero reading
       hold for ZERO_STABLE_MS, ignore any incoming weight — the value
       would be a bad average of leftover and new samples. */
    unsigned long now = millis();
    {
        hx711_status_t st = g_test_mode ? HX711_READY : scale_service_get_status();
        bool sensor_ok = (st == HX711_READY) || (st == HX711_CAL_REQUIRED);
        if (!sensor_ok) {
            g_load_armed = false;
            g_zero_stable_since = 0;
        } else if (w < WEIGHT_NOISE_FLOOR_KG) {
            if (g_zero_stable_since == 0) g_zero_stable_since = now;
            if (!g_load_armed && (now - g_zero_stable_since) >= ZERO_STABLE_MS) {
                g_load_armed = true;
                devlog_printf("[FLOW] Zero stable — ready to weigh");
            }
        } else {
            /* Any non-zero reading restarts the zero-stable timer. */
            g_zero_stable_since = 0;
        }
    }

    /* Publish a stability-held value so the shown weight stops flickering
       between adjacent 100 g steps. Stale-sample protection is still handled
       inside scale_service (filter reset + in_load_transition hold); this only
       adds a display-side hold on top. The flow state machine below keeps using
       the raw snapped `w`, so auto-add stability is unaffected. */
    float disp_w = stabilize_display_weight(w);
    if (disp_w != g_last_weight) {
        g_last_weight = disp_w;
        if (g_weight_update_cb) g_weight_update_cb(disp_w);
    }

    if (w < WEIGHT_NOISE_FLOOR_KG) {  /* under noise floor means empty */
        /* Pending-commit: weight removed → add line item now */
        if (g_weight_flow_state == WEIGHT_PENDING_COMMIT) {
            int qty = invoice_session_get_selected_qty();
            if (qty < 1) qty = 1;
            invoice_session_set_selected_qty(qty);
            invoice_session_add_weight_entry(g_pending_commit_weight);
            invoice_session_set_selected_qty(1);
            app_controller_notify_invoice_update();
            home_screen_hide_keypad();
            devlog_printf("[FLOW] Committed on remove: %.2f kg x %d",
                          g_pending_commit_weight, qty);
            g_pending_commit_weight = 0.0f;
        }

        if (g_weight_flow_state != WEIGHT_WAIT_FOR_LOAD) {
            g_weight_flow_state = WEIGHT_WAIT_FOR_LOAD;
            g_stable_weight = 0.0f;
            g_stable_start = 0;
            g_last_stable_snap = 0.0f;
            g_peak_weight = 0.0f;
            /* Force a fresh arm cycle for the next placement. */
            g_load_armed = false;
            g_zero_stable_since = now;
            /* Flush the scale's rolling buffer so the next placement starts
               from a clean state — prevents staircase ramp-up artifacts. */
            scale_service_reset_filter();
            /* Read window over: drop scale priority back to base and let
               WiFi/sync run again. */
            scale_service_set_priority_high(false);
#if ENABLE_WIFI_SERVICE
            wifi_ota_task_set_quiet_mode(false);
#endif
            devlog_printf("[FLOW] Weight removed, ready for next item (filter reset, wifi resumed, arming)");
        }
    } else if (!g_load_armed) {
        /* Weight is on the scale but the zero-stable arm hasn't completed
           (e.g. device booted with weight already on it, or user is
           re-placing too quickly after a previous item). Display tracks
           the real reading, but auto-commit is blocked — user must remove
           the weight to zero first, or use the manual SAVE button. */
    } else {
        switch (g_weight_flow_state) {
            case WEIGHT_WAIT_FOR_LOAD:
                g_weight_flow_state = WEIGHT_WAIT_FOR_STABLE;
                g_stable_weight = w;
                g_last_stable_snap = w;
                g_peak_weight = w;
                g_stable_start = millis();
                /* Active read window: scale runs as a WiFi/OTA peer while
                   background WiFi/sync work stays quiet. */
                scale_service_set_priority_high(true);
#if ENABLE_WIFI_SERVICE
                wifi_ota_task_set_quiet_mode(true);
#endif
                devlog_printf("[FLOW] Load detected: %.2f kg, waiting for stable (scale boosted, wifi quiet)", w);
                break;

            case WEIGHT_WAIT_FOR_STABLE:
                /* Heavy-machine readings rise then settle — track the peak and
                   only commit when the value has held at peak (within tolerance)
                   for the full stability window. This prevents capturing a
                   transitional/ramp-up value. */
                if (w > g_peak_weight) {
                    /* Still rising — update peak and restart timer */
                    g_peak_weight = w;
                    g_stable_weight = w;
                    g_last_stable_snap = w;
                    g_stable_start = millis();
                } else if ((g_peak_weight - w) >= WEIGHT_STABILITY_KG) {
                    /* Dropped significantly below peak — value not yet at rest */
                    g_peak_weight = w;
                    g_stable_weight = w;
                    g_last_stable_snap = w;
                    g_stable_start = millis();
                } else if (g_stable_start != 0 &&
                           (millis() - g_stable_start) > WEIGHT_STABILITY_MS) {
                    /* At peak (within tolerance) — hold pending until removal.
                       User can adjust qty during this window; default qty is 1. */
                    g_pending_commit_weight = g_peak_weight;
                    g_weight_flow_state = WEIGHT_PENDING_COMMIT;
                    scale_service_set_priority_high(false);
#if ENABLE_WIFI_SERVICE
                    wifi_ota_task_set_quiet_mode(false);
#endif
                    devlog_printf("[FLOW] Stable %.2f kg — pending, commit on removal (qty default 1)",
                                  g_pending_commit_weight);
                }
                break;

            case WEIGHT_PENDING_COMMIT:
                /* Holding stable weight until the user removes it.
                   Display keeps tracking; qty is set via the keypad. */
                break;

            case WEIGHT_WAIT_FOR_REMOVE:
                /* Manual save path — item already committed. Wait for zero. */
                break;
        }
    }
}

/* ========================================================
   REGISTER UI CALLBACKS
   ======================================================== */

void app_controller_register_sync_status_callback(ui_sync_status_cb_t cb)
{
    g_sync_status_cb = cb;
    devlog_printf("[CTRL] Sync status callback registered");
}

void app_controller_register_weight_update_callback(ui_weight_update_cb_t cb)
{
    g_weight_update_cb = cb;
    devlog_printf("[CTRL] Weight update callback registered");
}

void app_controller_register_calibration_callback(ui_calibration_cb_t cb)
{
    g_calibration_cb = cb;
    devlog_printf("[CTRL] Calibration callback registered");
}

void app_controller_register_invoice_callback(ui_invoice_cb_t cb)
{
    g_invoice_cb = cb;
    devlog_printf("[CTRL] Invoice callback registered");
}

void app_controller_register_device_name_callback(ui_device_name_cb_t cb)
{
    g_device_name_cb = cb;
    devlog_printf("[CTRL] Device name callback registered");
}

/* ========================================================
   INTERNAL HELPERS  
   ======================================================== */

static void app_controller_notify_invoice_update(void)
{
    /* Update qty display on home screen */
    home_screen_set_quantity(invoice_session_get_selected_qty());

    /* Refresh invoice item list */
    home_screen_refresh_invoice_details();

    if (g_invoice_cb) {
        g_invoice_cb(invoice_session_get_summary());
    }
}

static void app_controller_run_midnight_clear_check(void)
{
    unsigned long now_ms = millis();
    if((now_ms - g_last_midnight_check_ms) < 1000UL) return;
    g_last_midnight_check_ms = now_ms;

    if(!time_service_is_valid()) return;

    uint32_t today = time_service_today_epoch_day();
    uint32_t last_auto_clear_day = storage_load_last_auto_clear_day();

    if(last_auto_clear_day == 0) {
        storage_save_last_auto_clear_day(today);
        return;
    }

    if(today != last_auto_clear_day) {
        devlog_printf("[CTRL] Midnight reached -> auto clear all");
        app_controller_clear_all_data();
    }
}

/* Restore the home screen with all callbacks properly wired */
static void app_controller_restore_home_screen(void)
{
    scale_service_resume();
    /* Filter is stale after suspend — flush it and re-arm the zero gate so
       a leftover reading doesn't auto-trigger a load detection. */
    scale_service_reset_filter();
    g_weight_flow_state = WEIGHT_WAIT_FOR_LOAD;
    g_load_armed = false;
    g_zero_stable_since = 0;
    g_pending_commit_weight = 0.0f;
    lv_obj_t *home_scr = lv_obj_create(NULL);
    home_screen_create(home_scr);
    home_screen_register_callback([](int evt) {
        app_controller_handle_ui_event(evt);
    });

    /* Populate all data BEFORE making the screen active to avoid blank-frame flicker */
    home_screen_set_weight(g_last_weight);
    home_screen_set_quantity(invoice_session_get_selected_qty());
    home_screen_set_invoice(invoice_service_current_id());
    home_screen_refresh_invoice_details();
#if ENABLE_WIFI_SERVICE
    home_screen_set_sync_status(g_wifi_connected ? "Online" : "Offline");
#endif
    /* Restore device name — home_screen_create() resets the label to "Device: -" */
    {
        char dev_name[64] = {0};
        if(storage_load_device_name(dev_name, sizeof(dev_name)))
            home_screen_set_device(dev_name);
    }

    /* Fade-in the fully populated screen; auto_del cleans up the previous screen */
    lv_scr_load_anim(home_scr, LV_SCR_LOAD_ANIM_FADE_ON, 100, 0, true);
    devlog_printf("[CTRL] Returned to home");
}

/* ========================================================
   3-POINT CALIBRATION WIZARD STATE MACHINE
   ======================================================== */

static struct {
    int step;                /* 0=not started, 1-3=capture points, 4=done */
    float known_weights[3];
    long  raw_values[3];
    float slope;
    float offset;
    bool  result_valid;
    lv_timer_t *live_timer;
} wiz_state;

/* Linear regression: slope and offset from 3 points */
static bool compute_linear_regression(const long raw[3], const float known[3],
                                       int n, float *out_slope, float *out_offset)
{
    double sum_x = 0, sum_y = 0, sum_xy = 0, sum_x2 = 0;
    for(int i = 0; i < n; i++) {
        double x = (double)raw[i];
        double y = (double)known[i];
        sum_x  += x;
        sum_y  += y;
        sum_xy += x * y;
        sum_x2 += x * x;
    }
    double denom = (double)n * sum_x2 - sum_x * sum_x;
    if(fabs(denom) < 1e-10) return false;

    *out_slope  = (float)((n * sum_xy - sum_x * sum_y) / denom);
    *out_offset = (float)((sum_y - (*out_slope) * sum_x) / n);

    /* Validation: slope must be positive */
    if(*out_slope <= 0) return false;

    return true;
}

static void wiz_live_update(lv_timer_t *t)
{
    float w = scale_service_get_weight();
    long r = scale_service_get_raw();
    calibration_wizard_set_live(w, r);
}

static void open_calibration_wizard(lv_obj_t *from_scr)
{
    memset(&wiz_state, 0, sizeof(wiz_state));
    wiz_state.step = 1;  /* start at point 1 immediately */

    scale_service_resume();

    lv_obj_t *wiz_scr = lv_obj_create(NULL);
    calibration_wizard_create(wiz_scr);

    /* Start live update timer */
    wiz_state.live_timer = lv_timer_create(wiz_live_update, 200, NULL);

    calibration_wizard_register_callback([](int evt) {
        switch(evt) {
            case WIZ_EVT_BACK:
                if(wiz_state.live_timer) {
                    lv_timer_del(wiz_state.live_timer);
                    wiz_state.live_timer = NULL;
                }
                app_controller_restore_home_screen();
                break;

            case WIZ_EVT_NEXT: {
                if(wiz_state.step < 1 || wiz_state.step > 3) {
                    calibration_wizard_set_status("Calibration already complete!", 0xEF4444);
                    break;
                }

                /* Read user-entered weight from numeric keypad */
                float entered = calibration_wizard_get_entered_weight();
                if(entered <= 0.0f) {
                    calibration_wizard_set_status("Enter a valid weight (> 0) !", 0xEF4444);
                    break;
                }

                int idx = wiz_state.step - 1;
                wiz_state.known_weights[idx] = entered;

                /* Capture raw reading (averaged) */
                long raw = scale_service_get_raw_avg(20);
                wiz_state.raw_values[idx] = raw;

                char msg[64];
                snprintf(msg, sizeof(msg), "Point %d captured: raw=%ld for %.1f kg",
                         wiz_state.step, raw, entered);
                calibration_wizard_set_status(msg, 0x22C55E);
                devlog_printf("[CAL] %s", msg);

                calibration_wizard_clear_input();
                wiz_state.step++;

                if(wiz_state.step <= 3) {
                    snprintf(msg, sizeof(msg), "Step %d: Enter weight %d (kg) and CAPTURE",
                             wiz_state.step, wiz_state.step);
                    calibration_wizard_set_step(msg);
                } else {
                    /* All 3 points captured — compute regression */
                    calibration_wizard_set_step("Computing calibration...");

                    bool ok = compute_linear_regression(
                        wiz_state.raw_values, wiz_state.known_weights,
                        3, &wiz_state.slope, &wiz_state.offset
                    );

                    if(ok) {
                        wiz_state.result_valid = true;
                        wiz_state.step = 4;
                        calibration_wizard_set_step("Calibration successful!");
                        calibration_wizard_set_status("Review results and SAVE", 0x22C55E);
                        calibration_wizard_show_result(wiz_state.slope, wiz_state.offset);
                        calibration_wizard_enable_save(true);
                        devlog_printf("[CAL] Regression: slope=%.6f offset=%.2f",
                                      wiz_state.slope, wiz_state.offset);
                    } else {
                        wiz_state.result_valid = false;
                        calibration_wizard_set_step("Calibration FAILED");
                        calibration_wizard_set_status(
                            "Invalid readings. Check weights and retry.", 0xEF4444);
                        devlog_printf("[CAL] Regression failed!");
                    }
                }
                break;
            }

            case WIZ_EVT_SAVE: {
                if(!wiz_state.result_valid) {
                    calibration_wizard_set_status("No valid calibration to save!", 0xEF4444);
                    break;
                }

                /* Determine max capacity from the largest entered weight */
                float max_w = wiz_state.known_weights[0];
                for(int i = 1; i < 3; i++) {
                    if(wiz_state.known_weights[i] > max_w)
                        max_w = wiz_state.known_weights[i];
                }
                int max_cap = (int)(max_w + 0.5f);

                /* Build calibration profile */
                cal_profile_t cp;
                memset(&cp, 0, sizeof(cp));
                snprintf(cp.name, sizeof(cp.name), "%dKG", max_cap);
                cp.max_capacity = max_cap;
                cp.slope = wiz_state.slope;
                cp.offset = wiz_state.offset;
                cp.valid = true;

                /* Save to NVS as profile 0 (custom) */
                storage_save_cal_profile(0, &cp);
                storage_save_active_cal_index(0);

                /* Apply immediately */
                scale_service_set_cal_profile(&cp);

                calibration_wizard_set_status("Calibration saved! Returning...", 0x22C55E);
                devlog_printf("[CAL] Custom profile saved: %s (slope=%.6f offset=%.2f)",
                              cp.name, cp.slope, cp.offset);

                /* Return after brief delay */
                if(wiz_state.live_timer) {
                    lv_timer_del(wiz_state.live_timer);
                    wiz_state.live_timer = NULL;
                }
                lv_timer_create([](lv_timer_t *t) {
                    lv_timer_del(t);
                    app_controller_restore_home_screen();
                }, 1500, NULL);
                break;
            }
        }
    });

    lv_scr_load_anim(wiz_scr, LV_SCR_LOAD_ANIM_FADE_ON, 100, 0, true);
    devlog_printf("[CTRL] Calibration wizard opened");
}

/* ========================================================
   SETTINGS PASSWORD POPUP (numeric keypad)
   ======================================================== */

static const char *SETTINGS_PASSWORD = "1234";

static void settings_password_popup_show(void)
{
    lv_obj_t *overlay = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, DISPLAY_WIDTH, DISPLAY_HEIGHT);
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_70, 0);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);  /* block touches behind */
    lv_obj_center(overlay);

    lv_obj_t *card = lv_obj_create(overlay);
    lv_obj_set_size(card, 500, 420);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, ui_theme_card(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_border_color(card, ui_theme_border(), 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(card);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(title, ui_theme_accent(), 0);
    lv_label_set_text(title, LV_SYMBOL_SETTINGS "  Enter Password");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 10);

    lv_obj_t *ta = lv_textarea_create(card);
    lv_obj_set_size(ta, 400, 60);
    lv_obj_align(ta, LV_ALIGN_TOP_MID, 0, 55);
    lv_textarea_set_password_mode(ta, true);
    lv_textarea_set_max_length(ta, 10);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_placeholder_text(ta, "Password");
    lv_obj_set_style_text_font(ta, &lv_font_montserrat_28, 0);
    lv_obj_set_style_bg_color(ta, ui_theme_surface(), 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(ta, ui_theme_text(), 0);
    lv_obj_set_style_border_color(ta, ui_theme_accent(), 0);
    lv_obj_set_style_pad_all(ta, 10, 0);

    lv_obj_t *err_lbl = lv_label_create(card);
    lv_obj_set_style_text_font(err_lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(err_lbl, lv_color_hex(0xEF4444), 0);
    lv_label_set_text(err_lbl, "");
    lv_obj_align(err_lbl, LV_ALIGN_TOP_MID, 0, 120);

    /* Numeric keyboard */
    lv_obj_t *kb = lv_keyboard_create(card);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_NUMBER);
    lv_keyboard_set_textarea(kb, ta);
    lv_obj_set_size(kb, 480, 220);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 5);
    lv_obj_add_style(kb, &g_styles.kb_bg, LV_PART_MAIN);
    lv_obj_add_style(kb, &g_styles.kb_btn, LV_PART_ITEMS);

    /* Store overlay pointer — static to avoid heap alloc + double-free.
       Only one password popup exists at a time. */
    static lv_obj_t *s_pwd_overlay = NULL;
    static lv_obj_t *s_pwd_err_lbl = NULL;
    s_pwd_overlay = overlay;
    s_pwd_err_lbl = err_lbl;

    lv_obj_add_event_cb(kb, [](lv_event_t *e) {
        lv_event_code_t code = lv_event_get_code(e);
        if(!s_pwd_overlay) return;

        lv_obj_t *kb_obj = lv_event_get_target(e);
        lv_obj_t *ta_obj = lv_keyboard_get_textarea(kb_obj);

        if(code == LV_EVENT_READY) {
            const char *text = lv_textarea_get_text(ta_obj);
            if(text && strcmp(text, SETTINGS_PASSWORD) == 0) {
                /* Password correct — open settings */
                lv_obj_t *ov = s_pwd_overlay;
                s_pwd_overlay = NULL;
                s_pwd_err_lbl = NULL;
                lv_obj_del(ov);

                scale_service_suspend();
#if ENABLE_WIFI_SERVICE
                /* Leaving home — release the WiFi quiet hold so background
                   sync can run again while user is in settings. */
                wifi_ota_task_set_quiet_mode(false);
#endif
                lv_obj_t *scr = lv_scr_act();
                lv_obj_t *new_scr = lv_obj_create(NULL);
                settings_screen_create(new_scr);
                settings_screen_register_back_callback([]() {
                    app_controller_restore_home_screen();
                });
                settings_screen_register_calibration_callback([]() {
                    /* Open 3-point calibration wizard from settings */
                    lv_obj_t *cur = lv_scr_act();
                    open_calibration_wizard(cur);
                });
                lv_scr_load_anim(new_scr, LV_SCR_LOAD_ANIM_FADE_ON, 100, 0, true);
                devlog_printf("[CTRL] Settings unlocked");
            } else {
                /* Wrong password */
                if(s_pwd_err_lbl) lv_label_set_text(s_pwd_err_lbl, "Wrong password!");
                lv_textarea_set_text(ta_obj, "");
            }
        }
        if(code == LV_EVENT_CANCEL) {
            lv_obj_t *ov = s_pwd_overlay;
            s_pwd_overlay = NULL;
            s_pwd_err_lbl = NULL;
            if(ov) lv_obj_del(ov);
        }
    }, LV_EVENT_READY, NULL);

    lv_obj_add_event_cb(kb, [](lv_event_t *e) {
        if(!s_pwd_overlay) return;
        lv_obj_t *ov = s_pwd_overlay;
        s_pwd_overlay = NULL;
        s_pwd_err_lbl = NULL;
        lv_obj_del(ov);
    }, LV_EVENT_CANCEL, NULL);
}

/* ========================================================
   EDIT-QTY POPUP (numeric keypad) — edit a committed line item
   ======================================================== */

static void show_edit_qty_popup(uint8_t idx)
{
    const invoice_item_t *it = invoice_session_get(idx);
    if(!it) return;
    int cur_qty = it->qty;
    float item_w = it->weight;

    lv_obj_t *overlay = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, DISPLAY_WIDTH, DISPLAY_HEIGHT);
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_70, 0);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);   /* block touches behind */
    lv_obj_center(overlay);

    lv_obj_t *card = lv_obj_create(overlay);
    lv_obj_set_size(card, 500, 470);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, ui_theme_card(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_border_color(card, ui_theme_border(), 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(card);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(title, ui_theme_accent(), 0);
    {
        char tbuf[48];
        snprintf(tbuf, sizeof(tbuf), LV_SYMBOL_EDIT " Edit Qty  (%.1f kg)", item_w);
        lv_label_set_text(title, tbuf);
    }
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 12);

    lv_obj_t *ta = lv_textarea_create(card);
    lv_obj_set_size(ta, 420, 65);
    lv_obj_align(ta, LV_ALIGN_TOP_MID, 0, 60);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_max_length(ta, 4);
    lv_textarea_set_accepted_chars(ta, "0123456789");
    lv_obj_set_style_text_font(ta, &lv_font_montserrat_28, 0);
    {
        char qbuf[8];
        snprintf(qbuf, sizeof(qbuf), "%d", cur_qty);
        lv_textarea_set_text(ta, qbuf);
    }

    struct edit_qty_ctx { lv_obj_t *overlay; lv_obj_t *ta; uint8_t idx; };
    edit_qty_ctx *ctx = new edit_qty_ctx{overlay, ta, idx};

    lv_obj_t *kb = lv_keyboard_create(card);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_NUMBER);
    lv_keyboard_set_textarea(kb, ta);
    lv_obj_set_size(kb, 460, 300);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_add_style(kb, &g_styles.kb_bg, LV_PART_MAIN);
    lv_obj_add_style(kb, &g_styles.kb_btn, LV_PART_ITEMS);

    lv_obj_add_event_cb(kb, [](lv_event_t *e){
        edit_qty_ctx *c = (edit_qty_ctx *)lv_event_get_user_data(e);
        if(!c) return;
        const char *txt = lv_textarea_get_text(c->ta);
        int q = (txt && txt[0]) ? atoi(txt) : 0;
        if(q < 1) q = 1;
        invoice_session_set_item_qty(c->idx, q);
        app_controller_notify_invoice_update();
        lv_obj_t *ov = c->overlay;
        delete c;
        lv_obj_del(ov);
    }, LV_EVENT_READY, ctx);

    lv_obj_add_event_cb(kb, [](lv_event_t *e){
        edit_qty_ctx *c = (edit_qty_ctx *)lv_event_get_user_data(e);
        if(!c) return;
        lv_obj_t *ov = c->overlay;
        delete c;
        lv_obj_del(ov);
    }, LV_EVENT_CANCEL, ctx);
}

#if ENABLE_WIFI_SERVICE
/* Open WiFi list screen directly from home */
static void open_wifi_direct(lv_obj_t *home_scr)
{
    /* Guard: WiFi was skipped during crash-loop recovery — SDIO bus not initialized */
    if (!g_wifi_safe) {
        devlog_printf("[CTRL] WiFi blocked — recovery mode (SDIO not initialized)");
        /* Brief toast-style message on the current screen */
        lv_obj_t *msg = lv_label_create(lv_scr_act());
        lv_label_set_text(msg, "WiFi disabled (recovery mode)\nRestart to re-enable");
        lv_obj_set_style_text_color(msg, lv_color_hex(0xFF6B6B), 0);
        lv_obj_set_style_text_font(msg, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 80);
        /* Auto-delete after 3 seconds */
        lv_timer_t *t = lv_timer_create([](lv_timer_t *timer) {
            lv_obj_t *lbl = (lv_obj_t *)timer->user_data;
            if (lbl) lv_obj_del(lbl);
            lv_timer_del(timer);
        }, 3000, msg);
        lv_timer_set_repeat_count(t, 1);
        return;
    }

    /* Create a standalone WiFi list screen with back → home */
    lv_obj_t *wifi_scr = lv_obj_create(NULL);
    wifi_list_screen_create(wifi_scr);
    wifi_list_screen_register_back([]() {
        app_controller_restore_home_screen();
    });
    wifi_list_screen_register_select([](const char *ssid) {
        extern void wifi_password_popup_show(const char *ssid);
        wifi_password_popup_show(ssid);
    });
    lv_scr_load_anim(wifi_scr, LV_SCR_LOAD_ANIM_FADE_ON, 100, 0, true);

    /* Start scanning immediately */
    wifi_list_screen_start_scan();
    devlog_printf("[CTRL] WiFi screen opened from home");
}
#endif

/* ========================================================
   UI EVENT HANDLING - Entry point from UI layer
   ======================================================== */

void app_controller_handle_ui_event(int event_id)
{
    devlog_printf("[CTRL] UI Event: %d", event_id);

    lv_obj_t *scr = lv_scr_act();
    Serial.printf("[CTRL] event_id=%d, scr=%p\n", event_id, scr);
    
    switch (event_id) {
        case UI_EVT_SETTINGS:
            devlog_printf("[CTRL] → Settings (password required)");
            settings_password_popup_show();
            break;

#if ENABLE_WIFI_SERVICE
        case UI_EVT_WIFI_DIRECT:
            devlog_printf("[CTRL] → WiFi direct from home");
            open_wifi_direct(scr);
            break;
#endif

        case UI_EVT_RESTART:
        {
            devlog_printf("[CTRL] → Restart requested by user");

            /* Show "Restarting..." full-screen overlay so user sees feedback */
            lv_obj_t *overlay = lv_obj_create(lv_scr_act());
            lv_obj_remove_style_all(overlay);
            lv_obj_set_size(overlay, DISPLAY_WIDTH, DISPLAY_HEIGHT);
            lv_obj_set_style_bg_color(overlay, lv_color_hex(0x0F172A), 0);
            lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
            lv_obj_center(overlay);

            lv_obj_t *rlbl = lv_label_create(overlay);
            lv_obj_set_style_text_color(rlbl, lv_color_hex(0xF8FAFC), 0);
            lv_obj_set_style_text_font(rlbl, &lv_font_montserrat_28, 0);
            lv_label_set_text(rlbl, LV_SYMBOL_REFRESH "  Restarting...");
            lv_obj_center(rlbl);

            /* Force LVGL to render the overlay before shutting down */
            lv_refr_now(NULL);

            /* Graceful shutdown sequence */
            scale_service_suspend();

#if ENABLE_CLOUD_SYNC
            sync_service_deinit();
#endif
#if ENABLE_WIFI_SERVICE
            wifi_service_disconnect();
#endif
            Serial.flush();
            delay(300);   /* let services settle */

            /* Mark this as a clean (user-initiated) restart so the
               crash counter doesn't increment on the next boot.
               On ESP32-P4, ESP.restart() produces rst:0xc (SW_CPU_RESET)
               which esp_reset_reason() does NOT classify as ESP_RST_SW. */
            {
                Preferences rp;
                rp.begin("boot", false);
                rp.putBool("clean", true);
                rp.end();
            }

            ESP.restart();
            break;
        }

        case UI_EVT_HISTORY:
            devlog_printf("[CTRL] → Open history");
            Serial.println("[CTRL] Creating new screen...");
            Serial.flush();
            {
                lv_obj_t *new_scr = lv_obj_create(NULL);
                Serial.println("[CTRL] history_screen_create...");
                Serial.flush();
                history_screen_create(new_scr);
                Serial.println("[CTRL] history_screen_refresh...");
                Serial.flush();
                history_screen_refresh();
                Serial.println("[CTRL] Registering back callback...");
                Serial.flush();
                // Register back callback to return to home
                history_screen_register_back([]() {
                    app_controller_restore_home_screen();
                });
                lv_scr_load_anim(new_scr, LV_SCR_LOAD_ANIM_FADE_ON, 100, 0, true);
            }
            Serial.println("[CTRL] History screen loaded");
            break;

        case UI_EVT_RESET:
        {
            uint8_t cnt = invoice_session_count();
            uint32_t saved_id = invoice_service_current_id();
            devlog_printf("[CTRL] → Finalize S/N #%lu (%u items)",
                          saved_id, cnt);
            if (cnt > 0) {
                /* Compute totals before commit clears the session */
                uint32_t total_qty = 0;
                float total_weight = 0.0f;
                for(uint8_t i = 0; i < cnt; i++) {
                    const invoice_item_t *it = invoice_session_get(i);
                    if(it) {
                        total_qty += it->qty;
                        total_weight += it->weight * (float)it->qty;
                    }
                }

                invoice_session_commit();
                invoice_service_next();
                uint32_t next_id = invoice_service_current_id();
                devlog_printf("[CTRL] Saved. Next S/N #%lu", next_id);
                /* Show popup with invoice summary */
                home_screen_show_save_popup(saved_id, cnt, total_qty, total_weight);
            } else {
                devlog_printf("[CTRL] No items to finalize");
            }
            /* Reset keypad qty back to 1 */
            invoice_session_set_selected_qty(1);
            /* Update serial number on home screen */
            home_screen_set_invoice(invoice_service_current_id());
            app_controller_notify_invoice_update();
            break;
        }

        case UI_EVT_RESET_ALL:
            devlog_printf("[CTRL] → Reset ALL invoices");
            app_controller_clear_all_data();
            break;

        case UI_EVT_CALIBRATE:
        {
            devlog_printf("[CTRL] → Auto-zero calibration (home)");
            const cal_profile_t *cp = scale_service_get_cal_profile();
            if(cp && cp->valid) {
                /* Shift the offset so the current displayed weight maps to 0.
                   Formula: new_offset = old_offset - current_weight
                   Proof: slope * raw + new_offset
                        = (slope * raw + old_offset) - current_weight
                        = current_weight - current_weight = 0             */
                float current_w = scale_service_get_weight();
                cal_profile_t updated = *cp;
                updated.offset = cp->offset - current_w;
                scale_service_set_cal_profile(&updated);
                /* Persist the updated offset so it survives reboot */
                int idx = storage_load_active_cal_index();
                if(idx >= 0) storage_save_cal_profile(idx, &updated);
                devlog_printf("[CTRL] Auto-zero: weight=%.3f kg, offset %.4f → %.4f",
                              current_w, cp->offset, updated.offset);
            } else {
                /* No calibration profile active — fall back to hardware tare */
                scale_service_tare();
                devlog_printf("[CTRL] Auto-zero: hardware tare (no cal profile)");
            }
            /* Flush the 16-sample rolling buffer so display snaps to 0 */
            scale_service_reset_filter();
            home_screen_set_weight(0.0f);
            home_screen_set_sync_status("\xEF\x80\x8C ZERO SET!");
            lv_timer_create([](lv_timer_t *t) {
                lv_timer_del(t);
#if ENABLE_WIFI_SERVICE
                home_screen_set_sync_status(g_wifi_connected ? "Online" : "Offline");
#else
                home_screen_set_sync_status("Offline");
#endif
            }, 2000, NULL);
            break;
        }

        case UI_EVT_SET_ZERO:
        {
            /* Temporary soft-zero: capture the current reading as an in-RAM
               offset so the display reads 0 now. NOT persisted — on reboot the
               offset is gone and the original calibrated weight shows again. */
            float current_w = g_test_mode ? g_test_weight_val
                                          : scale_service_get_weight();
            g_soft_zero_offset = current_w;
            /* Snap the display (and its anti-flicker hold) straight to 0. */
            g_display_weight = 0.0f;
            g_display_candidate = 0.0f;
            g_display_cand_since = 0;
            g_last_weight = 0.0f;
            home_screen_set_weight(0.0f);
            home_screen_set_sync_status("\xEF\x80\x8C ZERO SET!");
            lv_timer_create([](lv_timer_t *t) {
                lv_timer_del(t);
#if ENABLE_WIFI_SERVICE
                home_screen_set_sync_status(g_wifi_connected ? "Online" : "Offline");
#else
                home_screen_set_sync_status("Offline");
#endif
            }, 2000, NULL);
            devlog_printf("[CTRL] SET ZERO (soft, RAM-only): offset=%.3f kg",
                          g_soft_zero_offset);
            break;
        }

        case UI_EVT_SAVE:
        {
            float raw_w = g_test_mode ? g_test_weight_val : scale_service_get_weight();
            /* Use the displayed (normalized) weight. Fall back to a fresh live
               read in the rare case the main loop hasn't published it yet, so a
               quick tap right after placing a load still captures the weight. */
            float add_w = g_last_weight;
            if (add_w < 0.05f) {
                float live = raw_w;
                if (live > 0.001f && g_manual_offset != 0.0f) {
                    live += g_manual_offset;
                    if (live < 0.0f) live = 0.0f;
                }
                add_w = normalize_weight_for_ui_and_items(live);
            }
            devlog_printf("[CTRL] → Add weight item (display=%.2f add=%.2f raw_filter=%.3f)",
                          g_last_weight, add_w, raw_w);
            if (add_w >= 0.05f) {
                invoice_session_add_weight_entry(add_w);
                invoice_session_set_selected_qty(1);
                /* Item is now committed to the session. Suppress the auto-add
                   path so lifting the load later does not add it a second time. */
                g_weight_flow_state = WEIGHT_WAIT_FOR_REMOVE;
                g_pending_commit_weight = 0.0f;
                g_stable_weight = add_w;
                g_stable_start = millis();
                scale_service_set_priority_high(false);
#if ENABLE_WIFI_SERVICE
                wifi_ota_task_set_quiet_mode(false);
#endif
                devlog_printf("[CTRL] Added weight %.2f kg (raw_filter=%.3f), qty %d",
                              g_last_weight, raw_w, invoice_session_get_selected_qty());
            } else {
                devlog_printf("[CTRL] Weight too low to save (%.2f)", g_last_weight);
            }
            app_controller_notify_invoice_update();
            home_screen_hide_keypad();
            break;
        }

        case UI_EVT_QTY_CHANGED:
            devlog_printf("[CTRL] → Qty set to %d", invoice_session_get_selected_qty());
            app_controller_notify_invoice_update();
            break;

        default:
            /* Edit-qty events sit above the remove range — test them first. */
            if (event_id >= UI_EVT_EDIT_ITEM_BASE) {
                uint8_t item_idx = event_id - UI_EVT_EDIT_ITEM_BASE;
                if (item_idx < invoice_session_count()) {
                    devlog_printf("[CTRL] → Edit qty of invoice item %d", item_idx);
                    show_edit_qty_popup(item_idx);
                }
            } else if (event_id >= UI_EVT_REMOVE_ITEM_BASE) {
                uint8_t item_idx = event_id - UI_EVT_REMOVE_ITEM_BASE;
                devlog_printf("[CTRL] → Remove invoice item %d", item_idx);
                invoice_session_remove(item_idx);
                app_controller_notify_invoice_update();
            }
            break;
    }
}

/* ========================================================
   SCALE SERVICE PROXIES
   ======================================================== */

float app_controller_get_weight(void)
{
    return scale_service_get_weight();
}

void app_controller_tare_scale(void)
{
    devlog_printf("[CTRL] Tare scale");
    scale_service_tare();
}

void app_controller_calibrate_scale(float known_weight)
{
    devlog_printf("[CTRL] Calibrate scale with %.2f", known_weight);
    // TODO: Implement calibration flow
}

/* ========================================================
   INVOICE SERVICE PROXIES
   ======================================================== */

void app_controller_add_invoice_item(const char *item_code)
{
    devlog_printf("[CTRL] Add invoice item: %s", item_code);
    // TODO: Implement
}

void app_controller_remove_invoice_item(uint8_t index)
{
    devlog_printf("[CTRL] Remove invoice item: %d", index);
    invoice_session_remove(index);
}

void app_controller_clear_invoice(void)
{
    devlog_printf("[CTRL] Clear invoice");
    invoice_session_clear();
}

/* ========================================================
   SETTINGS PROXIES
   ======================================================== */

const char *app_controller_get_device_name(void)
{
    static char name_buffer[64] = {0};
    storage_load_device_name(name_buffer, sizeof(name_buffer));
    return name_buffer;
}

void app_controller_set_device_name(const char *name)
{
    devlog_printf("[CTRL] Set device name: %s", name);
    storage_save_device_name(name);
    home_screen_set_device(name);
    if (g_device_name_cb) {
        g_device_name_cb(name);
    }
}

/* ========================================================
   WiFi SERVICE PROXIES (Optional)
   ======================================================== */

#if ENABLE_WIFI_SERVICE

void app_controller_start_wifi_scan(void)
{
    devlog_printf("[CTRL] Start WiFi scan");
    wifi_service_start_scan();
}

void app_controller_connect_wifi(const char *ssid, const char *password)
{
    if (!ssid || strlen(ssid) == 0) {
        devlog_printf("[WIFI] ERROR: SSID empty");
        return;
    }

    if (!password || strlen(password) < 8) {
        devlog_printf("[WIFI] ERROR: Invalid password");
        if (g_sync_status_cb) g_sync_status_cb("Invalid Password");
        return;
    }

    if (wifi_ota_task_is_ota_active()) {
        devlog_printf("[WIFI] OTA active, skipping connect");
        return;
    }

    devlog_printf("[WIFI] Connecting to: %s", ssid);
    wifi_service_connect(ssid, password);
}

const char *app_controller_get_wifi_status(void)
{
    return g_wifi_connected ? "Online" : "Offline";
}

#endif // ENABLE_WIFI_SERVICE

/* ========================================================
   DIAGNOSTIC QUERIES
   ======================================================== */

bool app_controller_is_wifi_enabled(void)
{
#if ENABLE_WIFI_SERVICE
    return true;
#else
    return false;
#endif
}

bool app_controller_is_ota_enabled(void)
{
#if ENABLE_OTA_UPDATES
    return true;
#else
    return false;
#endif
}

bool app_controller_is_sync_enabled(void)
{
#if ENABLE_CLOUD_SYNC
    return true;
#else
    return false;
#endif
}

void app_controller_set_test_mode(bool on)
{
    g_test_mode = on;
    if (on) {
        g_test_weight_ms = 0; /* trigger immediate first weight */
        g_test_weight_val = 0.0f;
        devlog_printf("[CTRL] Test mode ENABLED");
    } else {
        g_test_weight_val = 0.0f;
        devlog_printf("[CTRL] Test mode DISABLED");
    }
}

bool app_controller_is_test_mode(void)
{
    return g_test_mode;
}

void app_controller_set_manual_offset(float offset_kg)
{
    g_manual_offset = offset_kg;
    storage_save_offset(offset_kg);
    devlog_printf("[CTRL] Manual offset set to %.2f kg", offset_kg);
}

float app_controller_get_manual_offset(void)
{
    return g_manual_offset;
}

void app_controller_clear_all_data(void)
{
    invoice_session_clear();
    storage_clear_all_records();
    storage_reset_pending();
    invoice_service_reset();

    if(time_service_is_valid()) {
        uint32_t today = time_service_today_epoch_day();
        storage_save_last_day(today);
        storage_save_last_auto_clear_day(today);
    }

    home_screen_set_invoice(invoice_service_current_id());
    app_controller_notify_invoice_update();
    devlog_printf("[CTRL] All invoice data cleared");
}

bool app_controller_set_datetime(int year, int month, int day, int hour, int minute)
{
    bool ok = time_service_set_datetime(year, month, day, hour, minute, 0);
    if(!ok) return false;

    uint32_t today = time_service_today_epoch_day();
    storage_save_last_day(today);
    storage_save_last_auto_clear_day(today);
    devlog_printf("[CTRL] Time set to %04d-%02d-%02d %02d:%02d",
                  year, month, day, hour, minute);
    return true;
}

void app_controller_get_time_text(char *out, size_t max)
{
    time_service_format_datetime(out, max);
}
