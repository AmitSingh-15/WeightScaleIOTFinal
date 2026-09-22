# ESP32-P4 Weight Scale — Production Architecture Redesign

## 1. Full Architecture Diagram

```
┌─────────────────────────────── CORE 0 ───────────────────────────────┐
│                                                                       │
│  ┌──────────────────────────────────────────────────────────────┐     │
│  │                    ARDUINO loop() — 50ms                     │     │
│  │                                                              │     │
│  │   app_controller_loop()                                      │     │
│  │     ├── system_state_machine_tick()                          │     │
│  │     ├── weight_flow_processor()                              │     │
│  │     ├── hx711_status_monitor()                               │     │
│  │     ├── sync_service_loop()  (when IDLE + WiFi stable)       │     │
│  │     └── midnight_clear_check()                               │     │
│  └──────────────────────────────────────────────────────────────┘     │
│                                                                       │
│  ┌──────────────────────────────────────────────────────────────┐     │
│  │             LVGL Rendering Task  (vendor port)               │     │
│  │             Priority: 5  |  Stack: 8KB  |  Core 0            │     │
│  │             lv_timer_handler() every 5ms                     │     │
│  └──────────────────────────────────────────────────────────────┘     │
│                                                                       │
│  ┌─────────────────────────── UI LAYER ─────────────────────────┐    │
│  │  home_screen    settings_screen    wifi_list_screen           │    │
│  │  calibration_wizard_screen    history_screen                  │    │
│  │                                                              │    │
│  │  All UI ↔ Controller via callbacks (zero direct service      │    │
│  │  calls). All LVGL ops inside lvgl_port_lock/unlock.          │    │
│  └──────────────────────────────────────────────────────────────┘    │
│                                                                       │
└───────────────────────────────────────────────────────────────────────┘

┌─────────────────────────────── CORE 1 ───────────────────────────────┐
│                                                                       │
│  ┌──────────────────────────────────────────────────────────────┐     │
│  │          wifi_ota_task  — FreeRTOS Task                      │     │
│  │          Priority: 3  |  Stack: 6KB  |  Core 1               │     │
│  │                                                              │     │
│  │    Queue-driven command processor:                           │     │
│  │      CMD_INIT → wifi_service_init()                          │     │
│  │      CMD_SCAN → wifi_service_start_scan()                    │     │
│  │      CMD_CONNECT → wifi_service_connect()                    │     │
│  │      CMD_OTA → ota_safe_mode_execute()                       │     │
│  │                                                              │     │
│  │    Continuous: wifi_service_loop() every 20ms                │     │
│  └──────────────────────────────────────────────────────────────┘     │
│                                                                       │
│  ┌──────────────────────────────────────────────────────────────┐     │
│  │          scale_task  — FreeRTOS Task                         │     │
│  │          Priority: 2  |  Stack: 12KB  |  Core 1              │     │
│  │                                                              │     │
│  │    HX711 read → filter → EMA → auto-zero                    │     │
│  │    Suspendable via notification (for OTA/WiFi ops)           │     │
│  └──────────────────────────────────────────────────────────────┘     │
│                                                                       │
└───────────────────────────────────────────────────────────────────────┘

┌──────────────────────── SHARED (any core) ───────────────────────────┐
│  storage_service (NVS)    time_service (NTP)    devlog               │
│  invoice_service          invoice_session_service                    │
└──────────────────────────────────────────────────────────────────────┘
```

---

## 2. FreeRTOS Task Design

| Task | Core | Priority | Stack | Wake | Purpose |
|------|------|----------|-------|------|---------|
| `LVGL render` | 0 | 5 | 8KB | 5ms timer | LVGL `lv_timer_handler()` — vendor port, don't touch |
| `Arduino loop()` | 0 | 1 | default | 50ms delay | `app_controller_loop()` — state machine, weight flow, sync |
| `wifi_ota_task` | 1 | **3** | **6KB** (was 4KB) | Queue + 20ms poll | WiFi loop, scan, connect, OTA download |
| `scale_task` | 1 | **2** | 12KB | 20ms HX711 poll | HX711 read, filter, EMA, auto-zero |

**Priority rationale (higher = more important):**
- LVGL (5): Display must never stutter. Vendor-managed.
- WiFi/OTA (3): Network operations need consistent servicing for SDIO. Higher than scale because SDIO has tight timing.
- Scale (2): HX711 is tolerant of 50ms jitter. Can be suspended during OTA.
- Arduino loop (1): App logic runs at 20Hz, no real-time constraint.

---

## 3. Refactored Module Structure

```
WeightScale_Base/
├── config/
│   └── app_config.h              # Feature flags, pin defs, display size
│
├── core/                          # NEW: System infrastructure
│   ├── system_state.h             # Central state machine enum + API
│   ├── system_state.cpp           # State transitions, guards
│   ├── event_bus.h                # Lightweight publish/subscribe
│   └── event_bus.cpp              # FreeRTOS queue-based event dispatch
│
├── services/                      # Business logic (no UI, no LVGL)
│   ├── wifi_service.h/.cpp        # WiFi STA management, scan, connect
│   ├── ota_service.h/.cpp         # OTA version check + safe download
│   ├── scale_service_v2.h/.cpp    # HX711 FreeRTOS task, filtering
│   ├── sync_service.h/.cpp        # Cloud bulk upload
│   ├── storage_service.h/.cpp     # NVS abstraction
│   ├── time_service.h/.cpp        # NTP sync
│   ├── invoice_service.h/.cpp     # Invoice ID generation
│   └── invoice_session_service.h/.cpp
│
├── tasks/                         # NEW: FreeRTOS task wrappers
│   ├── wifi_ota_task.h/.cpp       # Core 1 WiFi/OTA worker
│   └── (scale_task lives inside scale_service_v2.cpp - keep as-is)
│
├── ui/                            # LVGL screens (no service calls)
│   ├── ui_styles.h/.cpp           # Theme, colors, shared styles
│   ├── home_screen.h/.cpp
│   ├── settings_screen.h/.cpp
│   ├── wifi_list_screen.h/.cpp
│   ├── calibration_wizard_screen.h/.cpp
│   ├── history_screen.h/.cpp
│   └── device_name_screen.h/.cpp
│
├── app/
│   ├── app_controller.h/.cpp      # Orchestrator: UI ↔ Services bridge
│   └── app_config.h               # (legacy compat, forwards to config/)
│
└── WeightScale_Base.ino           # setup() + loop() — minimal
```

**Key rules:**
- `ui/` files NEVER `#include` any service directly. They call controller callbacks.
- `services/` files NEVER `#include <lvgl.h>`. They expose pure C/C++ APIs.
- `app_controller.cpp` is the ONLY file that bridges UI ↔ services.

---

## 4. Central System State Machine

### States

```c
typedef enum {
    SYS_BOOT,       // Hardware init, LDO, display, LVGL
    SYS_INIT,       // Services starting, crash loop check
    SYS_IDLE,       // Normal operation — weight reading, UI responsive
    SYS_BUSY,       // Network operation in progress (sync)
    SYS_OTA,        // OTA safe mode — everything suspended except WiFi
    SYS_ERROR,      // Recoverable error (sensor disconnected, WiFi down)
    SYS_RECOVERY    // Crash loop detected — WiFi disabled, minimal mode
} system_state_t;
```

### Transition Table

```
BOOT ──────────────→ INIT        (LDO + display + LVGL ready)
INIT ──────────────→ IDLE        (all services started, crash counter < 3)
INIT ──────────────→ RECOVERY    (crash counter >= 3)
IDLE ──────────────→ BUSY        (sync starts / scan starts)
IDLE ──────────────→ OTA         (OTA update available, user confirms)
IDLE ──────────────→ ERROR       (HX711 disconnect, WiFi fail after retries)
BUSY ──────────────→ IDLE        (operation complete)
OTA ───────────────→ IDLE        (OTA failed, rollback)
OTA ───────────────→ BOOT        (OTA success, ESP.restart())
ERROR ─────────────→ IDLE        (condition resolved)
RECOVERY ──────────→ IDLE        (user power-cycles, counter resets)
```

### Implementation Pattern

```cpp
// core/system_state.h
#pragma once

typedef enum {
    SYS_BOOT, SYS_INIT, SYS_IDLE, SYS_BUSY,
    SYS_OTA, SYS_ERROR, SYS_RECOVERY
} system_state_t;

system_state_t sys_state_get(void);
bool sys_state_transition(system_state_t to);  // returns false if illegal
bool sys_state_is(system_state_t s);
const char* sys_state_name(system_state_t s);

// core/system_state.cpp
#include "system_state.h"
#include "devlog.h"

static system_state_t g_state = SYS_BOOT;

// Allowed transitions matrix
static const bool ALLOWED[][7] = {
    //                BOOT  INIT  IDLE  BUSY  OTA   ERR   RECV
    /* BOOT */     { false, true, false,false,false,false,false },
    /* INIT */     { false,false, true, false,false,false,true  },
    /* IDLE */     { false,false,false, true, true, true, false },
    /* BUSY */     { false,false, true, false,false,true, false },
    /* OTA  */     { true, false, true, false,false,false,false },
    /* ERROR*/     { false,false, true, false,false,false,false },
    /* RECV */     { false,false, true, false,false,false,false },
};

bool sys_state_transition(system_state_t to) {
    if (!ALLOWED[g_state][to]) {
        devlog_printf("[SYS] BLOCKED transition %s → %s",
                      sys_state_name(g_state), sys_state_name(to));
        return false;
    }
    devlog_printf("[SYS] %s → %s", sys_state_name(g_state), sys_state_name(to));
    g_state = to;
    return true;
}
```

### Integration with Existing Code

In `app_controller_init()`:
```cpp
sys_state_transition(SYS_INIT);
// ... existing init ...
if (crash_count > 3) {
    sys_state_transition(SYS_RECOVERY);  // replaces g_wifi_safe = false
} else {
    sys_state_transition(SYS_IDLE);
}
```

In `app_controller_loop()`:
```cpp
// Guard: sync only runs in IDLE
if (sys_state_is(SYS_IDLE) && g_wifi_state == WIFI_STATE_STABLE) {
    sys_state_transition(SYS_BUSY);
    sync_service_loop();
    sys_state_transition(SYS_IDLE);
}
```

---

## 5. WiFi System — Android-Like Design

### Current Problems
1. No RSSI sorting in scan results
2. No scan caching — every screen open re-scans
3. Scan suspends scale (bad UX)
4. No visual connection states per network
5. Auto-connect cycles blindly

### New WiFi Architecture

```cpp
// wifi_service.h — Enhanced scan result
typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t encryption;    // WIFI_AUTH_OPEN, WIFI_AUTH_WPA2_PSK, etc.
    bool saved;            // password exists in NVS
    wifi_net_state_t state; // NONE, CONNECTING, CONNECTED, FAILED
} wifi_scan_entry_t;

typedef enum {
    WIFI_NET_NONE,
    WIFI_NET_SAVED,        // "Saved"
    WIFI_NET_CONNECTING,   // "Connecting..."
    WIFI_NET_CONNECTED,    // "Connected"
    WIFI_NET_FAILED        // "Failed"
} wifi_net_state_t;
```

### Scan Caching + Cooldown

```cpp
// Inside wifi_service.cpp
#define SCAN_CACHE_VALID_MS    15000   // Cache valid for 15s
#define SCAN_COOLDOWN_MS       5000    // Min 5s between scans
#define SCAN_BG_INTERVAL_MS    30000   // Background refresh every 30s

static wifi_scan_entry_t g_scan_cache[20];
static uint8_t g_scan_cache_count = 0;
static unsigned long g_scan_cache_time = 0;
static unsigned long g_last_scan_start = 0;

bool wifi_service_get_cached_results(wifi_scan_entry_t *out, uint8_t *count, uint8_t max) {
    if (g_scan_cache_count == 0) return false;
    if ((millis() - g_scan_cache_time) > SCAN_CACHE_VALID_MS) return false;

    *count = min(g_scan_cache_count, max);
    memcpy(out, g_scan_cache, (*count) * sizeof(wifi_scan_entry_t));
    return true;
}

void wifi_service_request_scan(bool force) {
    // Use cache if fresh enough and not forced
    if (!force && g_scan_cache_count > 0 &&
        (millis() - g_scan_cache_time) < SCAN_CACHE_VALID_MS) {
        // Notify UI with cached data immediately
        notify_scan_complete(g_scan_cache, g_scan_cache_count);
        return;
    }

    // Cooldown enforcement
    if ((millis() - g_last_scan_start) < SCAN_COOLDOWN_MS) {
        return;
    }

    g_last_scan_start = millis();
    // Start async scan — NO scale suspension needed
    WiFi.scanNetworks(true);  // async
    scan_in_progress = true;
}
```

### RSSI Sorting + Enrichment (on scan complete)

```cpp
static void process_scan_results(int count) {
    g_scan_cache_count = min((uint8_t)count, (uint8_t)20);

    for (uint8_t i = 0; i < g_scan_cache_count; i++) {
        strncpy(g_scan_cache[i].ssid, WiFi.SSID(i).c_str(), 32);
        g_scan_cache[i].rssi = WiFi.RSSI(i);
        g_scan_cache[i].encryption = WiFi.encryptionType(i);
        g_scan_cache[i].saved = storage_find_wifi_password(
            g_scan_cache[i].ssid, NULL, 0);
        g_scan_cache[i].state = WIFI_NET_NONE;

        // Mark connected network
        if (state == WIFI_CONNECTED &&
            strcmp(g_scan_cache[i].ssid, connected_ssid) == 0) {
            g_scan_cache[i].state = WIFI_NET_CONNECTED;
        }
        // Mark saved
        else if (g_scan_cache[i].saved) {
            g_scan_cache[i].state = WIFI_NET_SAVED;
        }
    }

    // Sort by: connected first, then saved, then by RSSI descending
    // Simple insertion sort (max 20 elements)
    for (int i = 1; i < g_scan_cache_count; i++) {
        wifi_scan_entry_t key = g_scan_cache[i];
        int j = i - 1;
        while (j >= 0 && compare_entries(&g_scan_cache[j], &key) > 0) {
            g_scan_cache[j + 1] = g_scan_cache[j];
            j--;
        }
        g_scan_cache[j + 1] = key;
    }

    g_scan_cache_time = millis();
    WiFi.scanDelete();
}

static int compare_entries(const wifi_scan_entry_t *a, const wifi_scan_entry_t *b) {
    // Connected first
    if (a->state == WIFI_NET_CONNECTED && b->state != WIFI_NET_CONNECTED) return -1;
    if (b->state == WIFI_NET_CONNECTED && a->state != WIFI_NET_CONNECTED) return 1;
    // Saved second
    if (a->saved && !b->saved) return -1;
    if (b->saved && !a->saved) return 1;
    // Then by RSSI (higher = better)
    return b->rssi - a->rssi;
}
```

### Retry + Fallback Logic

```cpp
// Connection retry strategy (already partially implemented, needs cleanup)
#define CONNECT_TIMEOUT_MS     15000   // 15s per attempt (was 20s)
#define CONNECT_RETRY_DELAY_MS 10000   // Wait 10s between retries
#define MAX_RETRIES_PER_NET    2       // 2 tries per network (was 3)
#define MAX_TOTAL_CYCLES       2       // Cycle through all saved nets 2x

// On connection failure:
// 1. Try same network once more (quick retry)
// 2. Move to next saved network
// 3. After cycling through all saved networks twice, stop
// 4. Background retry after 5 minutes of idle
```

### WiFi List Screen Enhancements

```cpp
// Per-row rendering in wifi_list_screen.cpp
static void render_scan_row(lv_obj_t *list, const wifi_scan_entry_t *entry, int idx) {
    lv_obj_t *row = lv_obj_create(list);
    // ... sizing/styling ...

    // SSID label
    lv_obj_t *ssid_lbl = lv_label_create(row);
    lv_label_set_text(ssid_lbl, entry->ssid);

    // RSSI signal strength icon
    lv_obj_t *rssi_icon = lv_label_create(row);
    if (entry->rssi > -50)       lv_label_set_text(rssi_icon, LV_SYMBOL_WIFI);      // Strong
    else if (entry->rssi > -70)  lv_label_set_text(rssi_icon, LV_SYMBOL_WIFI);      // Medium
    else                         lv_label_set_text(rssi_icon, LV_SYMBOL_WARNING);    // Weak

    // dBm text
    char rssi_buf[8];
    snprintf(rssi_buf, sizeof(rssi_buf), "%ddB", entry->rssi);
    lv_obj_t *rssi_lbl = lv_label_create(row);
    lv_label_set_text(rssi_lbl, rssi_buf);

    // Status text
    lv_obj_t *status_lbl = lv_label_create(row);
    switch (entry->state) {
        case WIFI_NET_CONNECTED:  lv_label_set_text(status_lbl, "Connected");
                                  lv_obj_set_style_text_color(status_lbl, lv_color_hex(0x22C55E), 0);
                                  break;
        case WIFI_NET_CONNECTING: lv_label_set_text(status_lbl, "Connecting...");
                                  break;
        case WIFI_NET_SAVED:      lv_label_set_text(status_lbl, "Saved");
                                  break;
        case WIFI_NET_FAILED:     lv_label_set_text(status_lbl, "Failed");
                                  lv_obj_set_style_text_color(status_lbl, lv_color_hex(0xEF4444), 0);
                                  break;
        default:
            // Lock icon for secured
            if (entry->encryption != WIFI_AUTH_OPEN) {
                lv_label_set_text(status_lbl, LV_SYMBOL_LOCK " Secured");
            } else {
                lv_label_set_text(status_lbl, "Open");
            }
            break;
    }
}
```

### Key Changes Summary
- **No scale suspension during scan** — async scan doesn't contend with HX711
- **Cache results** — opening WiFi screen shows cached data instantly, background refresh
- **RSSI + state per row** — Android-like visual hierarchy
- **Cooldown** — prevents scan spam from rapid screen open/close

---

## 6. OTA Safe Mode Design

### Current Problems
1. OTA runs on same task as wifi_service_loop() — 4KB stack, too small
2. `client.setInsecure()` + no timeout on `stream->readBytes()` → hangs
3. SDIO contention: LVGL render + HX711 + OTA download all hitting bus
4. No download timeout per-chunk — just a 2-min global that fires too late
5. No retry — single attempt, failure = stuck until next trigger
6. Scale/sync suspension is half-done (sync_service_deinit loses state)

### Safe Mode Sequence

```
USER TAPS "CHECK UPDATE"
        │
        ▼
    [Version check]  ← lightweight, runs in normal mode
        │
        ├── No update → return
        │
        ▼
    [Update available] → Show confirmation dialog
        │
        ▼
    [User confirms] → ENTER OTA SAFE MODE
        │
        ├── 1. sys_state_transition(SYS_OTA)
        ├── 2. Show OTA overlay (progress bar, block all touches)
        ├── 3. scale_service_suspend()          ← stop HX711 reads
        ├── 4. sync_service_pause()             ← pause, don't deinit
        ├── 5. Pause LVGL animations            ← reduce render load
        ├── 6. Wait 2s for SDIO to settle
        │
        ▼
    [Download phase]
        ├── Chunk size: 512 bytes (not 265, not 1024)
        ├── Per-chunk delay: 20ms (SDIO breathing room)
        ├── Per-chunk timeout: 10s (not infinite)
        ├── Stall detection: if 0 bytes for 15s → retry from scratch
        ├── Progress: update UI every 2% (not every 1%)
        ├── Max retries: 3 (with increasing delay: 5s, 15s, 30s)
        │
        ├── On success:
        │     ├── Update.end(true)
        │     ├── Save version to NVS
        │     ├── Show "Rebooting..." for 2s
        │     └── ESP.restart()
        │
        └── On failure (all retries exhausted):
              ├── Update.abort()
              ├── scale_service_resume()
              ├── sync_service_resume()
              ├── sys_state_transition(SYS_IDLE)
              ├── Show "Update failed. Try later."
              └── Hide OTA overlay after 3s
```

### Critical OTA Code Pattern

```cpp
// ota_service.cpp — rewritten download loop

#define OTA_CHUNK_SIZE          512
#define OTA_CHUNK_DELAY_MS      20
#define OTA_CHUNK_TIMEOUT_MS    10000   // 10s per chunk read
#define OTA_STALL_TIMEOUT_MS    15000   // 15s with zero progress = stall
#define OTA_MAX_RETRIES         3
#define OTA_RETRY_DELAYS_MS     {5000, 15000, 30000}

static bool ota_download_firmware(const char *url, int totalSize) {
    static const int retry_delays[] = OTA_RETRY_DELAYS_MS;

    for (int attempt = 0; attempt < OTA_MAX_RETRIES; attempt++) {
        if (attempt > 0) {
            devlog_printf("[OTA] Retry %d/%d in %dms",
                          attempt + 1, OTA_MAX_RETRIES, retry_delays[attempt - 1]);
            if (display_cb) display_cb("OTA: Retrying...");
            vTaskDelay(pdMS_TO_TICKS(retry_delays[attempt - 1]));
        }

        WiFiClientSecure client;
        client.setInsecure();
        client.setTimeout(OTA_CHUNK_TIMEOUT_MS / 1000);  // seconds

        HTTPClient http;
        http.begin(client, url);
        http.setTimeout(OTA_CHUNK_TIMEOUT_MS);
        int code = http.GET();

        if (code != 200) {
            devlog_printf("[OTA] HTTP %d on attempt %d", code, attempt + 1);
            http.end();
            continue;
        }

        if (!Update.begin(totalSize)) {
            devlog_printf("[OTA] Update.begin() failed");
            http.end();
            continue;
        }

        WiFiClient *stream = http.getStreamPtr();
        uint8_t buf[OTA_CHUNK_SIZE];
        int written = 0;
        int lastPct = -1;
        unsigned long last_progress_ms = millis();

        bool download_ok = true;

        while (written < totalSize) {
            // ── Stall detection ──
            if ((millis() - last_progress_ms) > OTA_STALL_TIMEOUT_MS) {
                devlog_printf("[OTA] STALL at %d/%d (%d%%)",
                              written, totalSize, written * 100 / totalSize);
                download_ok = false;
                break;
            }

            int avail = stream->available();
            if (avail <= 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }

            int toRead = min(avail, OTA_CHUNK_SIZE);
            int len = stream->readBytes(buf, toRead);

            if (len <= 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }

            size_t wr = Update.write(buf, len);
            if (wr != (size_t)len) {
                devlog_printf("[OTA] Flash write error at %d", written);
                download_ok = false;
                break;
            }

            written += len;
            last_progress_ms = millis();

            // ── Progress UI (every 2%) ──
            int pct = (written * 100) / totalSize;
            if (pct >= lastPct + 2) {
                lastPct = pct;
                if (progress_cb) progress_cb(pct);
                if (pct % 10 == 0) {
                    devlog_printf("[OTA] %d%% (%d/%d)", pct, written, totalSize);
                }
            }

            // ── SDIO breathing room ──
            vTaskDelay(pdMS_TO_TICKS(OTA_CHUNK_DELAY_MS));
        }

        http.end();

        if (download_ok && written >= totalSize) {
            if (Update.end(true)) {
                return true;  // SUCCESS
            }
            devlog_printf("[OTA] Update.end() failed");
        } else {
            Update.abort();
        }
    }

    return false;  // All retries exhausted
}
```

### Why 512-byte Chunks
- 265 bytes (current): Too small, excessive loop overhead, more SDIO transactions
- 1024 bytes (previous): Too large for the SDIO bus under contention — causes buffer overflow errors (0x109)
- 512 bytes: Sweet spot — fits in one SDIO transfer frame, reduces transaction count vs 265, avoids buffer pressure vs 1024

### LVGL During OTA
```cpp
// Before OTA download:
// 1. Show static overlay with progress bar
// 2. Delete all timers except the OTA progress timer
// 3. LVGL still renders (the overlay), but there's nothing dynamic to render
// This keeps the progress bar visible without heavy LVGL load
```

---

## 7. HX711 Status Detection Logic

### Status Enum

```cpp
typedef enum {
    HX711_STATUS_READY,           // "Sensor Ready" — stable reads
    HX711_STATUS_STABILIZING,     // "Stabilizing..." — EMA converging
    HX711_STATUS_NO_SENSOR,       // "No Sensor" — no valid reads for 5s
    HX711_STATUS_CAL_REQUIRED,    // "Calibration Required" — no cal profile
    HX711_STATUS_OVERLOAD         // "Overload!" — reading > max_capacity
} hx711_status_t;
```

### Detection Logic (inside scale_task)

```cpp
// Add to scale_service_v2.cpp

static volatile hx711_status_t g_hx711_status = HX711_STATUS_STABILIZING;
static unsigned long g_last_valid_read_ms = 0;
static int g_consecutive_ready_fails = 0;

// Inside the scale_task while(true) loop:

if (scale.is_ready()) {
    g_last_valid_read_ms = millis();
    g_consecutive_ready_fails = 0;

    if (!activeCal.valid) {
        g_hx711_status = HX711_STATUS_CAL_REQUIRED;
    } else if (!buffer_full) {
        g_hx711_status = HX711_STATUS_STABILIZING;
    } else if (activeCal.valid &&
               filtered_weight > activeCal.max_capacity * 1.1f) {
        g_hx711_status = HX711_STATUS_OVERLOAD;
    } else {
        g_hx711_status = HX711_STATUS_READY;
    }
} else {
    g_consecutive_ready_fails++;
    if (g_consecutive_ready_fails > 50 ||  // ~1s of failures
        (g_last_valid_read_ms != 0 &&
         (millis() - g_last_valid_read_ms) > 5000)) {
        g_hx711_status = HX711_STATUS_NO_SENSOR;
    }
}

// Public API:
hx711_status_t scale_service_get_status(void) {
    return g_hx711_status;
}
```

### UI Integration (home_screen.cpp)

```cpp
// Bottom status bar on home screen
static lv_obj_t *lbl_sensor_status = NULL;

// Called from app_controller_loop() every 500ms:
void home_screen_set_sensor_status(hx711_status_t status) {
    if (!lbl_sensor_status || !lv_obj_is_valid(lbl_sensor_status)) return;

    const char *text;
    uint32_t color;

    switch (status) {
        case HX711_STATUS_READY:
            text = LV_SYMBOL_OK " Sensor Ready";
            color = 0x22C55E;  // green
            break;
        case HX711_STATUS_STABILIZING:
            text = LV_SYMBOL_REFRESH " Stabilizing...";
            color = 0xF59E0B;  // amber
            break;
        case HX711_STATUS_NO_SENSOR:
            text = LV_SYMBOL_WARNING " No Sensor";
            color = 0xEF4444;  // red
            break;
        case HX711_STATUS_CAL_REQUIRED:
            text = LV_SYMBOL_SETTINGS " Calibration Required";
            color = 0xF97316;  // orange
            break;
        case HX711_STATUS_OVERLOAD:
            text = LV_SYMBOL_WARNING " OVERLOAD!";
            color = 0xEF4444;  // red
            break;
    }

    lv_label_set_text(lbl_sensor_status, text);
    lv_obj_set_style_text_color(lbl_sensor_status, lv_color_hex(color), 0);
}
```

---

## 8. Performance Optimization Strategy

### Problem 1: Blocking Operations in UI Thread

**Current:** `app_controller_loop()` runs on Core 0 main loop and calls `sync_service_loop()` which does blocking HTTPS requests.

**Fix:** Move sync to event-driven with timeout guards.

```cpp
// sync_service_loop() already has guards, but add hard timeout:
void sync_service_loop(void) {
    // ... existing guards ...

    // CRITICAL: Set hard timeout on HTTPClient
    http.setTimeout(5000);              // 5s max per HTTP operation
    client.setTimeout(5);               // 5s TLS handshake

    // ... rest of sync logic ...

    // NEVER block longer than 8s total in one loop iteration
}
```

### Problem 2: OTA Check Spam

**Current:** Settings screen OTA button enqueues `CMD_OTA_CHECK` repeatedly without cooldown.

**Fix:**
```cpp
// In wifi_ota_task.cpp — add OTA cooldown at task level
static unsigned long g_last_ota_cmd_ms = 0;

case WIFI_TASK_CMD_OTA_CHECK:
    if ((millis() - g_last_ota_cmd_ms) < 30000) {  // 30s cooldown
        devlog_printf("[WIFI_TASK] OTA check cooldown, skipping");
        break;
    }
    g_last_ota_cmd_ms = millis();
    ota_service_check_and_update();
    break;
```

### Problem 3: Memory Fragmentation

**Current:** `String` objects created/destroyed frequently in sync (JSON payload), WiFi (SSID), OTA (version).

**Fix:**
```cpp
// Use static buffers instead of String where possible
// sync_service.cpp — replace String build_payload() with:
static char g_sync_payload[2048];  // Static buffer, reused

static int build_payload(char *buf, size_t buf_size) {
    // Build JSON directly into static buffer using snprintf
    // Returns length, or 0 if nothing to sync
    int pos = 0;
    pos += snprintf(buf + pos, buf_size - pos, "{\"invoiceId\":%lu,", g_syncing_invoice_id);
    // ... etc ...
    return pos;
}
```

### Problem 4: Task Priority Issues

**Current:** WiFi/OTA task at priority 2, scale at priority 1 (from config). Both on Core 1.

**Fix:** Already addressed in Task Design (Section 2). WiFi/OTA → 3, Scale → 2. This ensures SDIO operations get serviced promptly while scale can yield during WiFi bursts.

### Problem 5: LVGL Load During Background Operations

**Current:** LVGL renders full screen at default rate even when OTA is downloading.

**Fix:**
```cpp
// During OTA safe mode, reduce LVGL refresh rate:
// The OTA overlay is static — only the progress bar updates.
// Reduce LVGL timer period from 5ms to 50ms during OTA:

void ota_reduce_lvgl_load(void) {
    // LVGL vendor port controls this — we can't change the task period.
    // Instead: ensure no animations are running, no scrolling lists,
    // no timers that trigger invalidation.
    //
    // Practical approach: the OTA overlay covers everything,
    // and we only call lv_bar_set_value() every 2%.
    // This means LVGL's diff algorithm finds almost nothing to redraw.
}
```

### Problem 6: wifi_service_loop() Runs at 20ms Cadence Even When Idle

**Fix:** Adaptive polling:
```cpp
// wifi_ota_task.cpp — worker loop
while (true) {
    if (xQueueReceive(wifi_ota_cmd_queue, &msg, pdMS_TO_TICKS(idle_poll_ms))) {
        // ... process command ...
        idle_poll_ms = 20;  // Fast polling when active
    } else {
        // No command — run wifi_service_loop()
        wifi_service_loop();

        // Adaptive delay: fast during scan/connect, slow when stable
        if (wifi_service_state() == WIFI_CONNECTED &&
            !scan_in_progress && !ota_service_is_busy()) {
            idle_poll_ms = 100;  // Slow poll when idle — saves CPU
        } else {
            idle_poll_ms = 20;   // Fast poll during active operations
        }
    }

    vTaskDelay(pdMS_TO_TICKS(idle_poll_ms));
}
```

---

## 9. Reliability & Safety

### Watchdog Integration

```cpp
// In wifi_ota_task.cpp — prevent task starvation
#include <esp_task_wdt.h>

static void wifi_ota_worker_task(void *param) {
    // Register with task watchdog (30s timeout)
    esp_task_wdt_add(NULL);

    while (true) {
        esp_task_wdt_reset();  // Feed watchdog every loop

        // ... existing loop body ...
    }
}
```

### Memory Monitoring

```cpp
// In app_controller_loop() — periodic heap check
static unsigned long g_last_heap_check = 0;

void app_controller_check_heap(void) {
    if ((millis() - g_last_heap_check) < 60000) return;  // Every 60s
    g_last_heap_check = millis();

    size_t free_heap = esp_get_free_heap_size();
    size_t largest_block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t min_free = esp_get_minimum_free_heap_size();

    devlog_printf("[HEAP] Free: %u  Largest: %u  Min-ever: %u",
                  free_heap, largest_block, min_free);

    // Critical threshold: if free heap < 20KB, something is leaking
    if (free_heap < 20480) {
        devlog_printf("[HEAP] ⚠ LOW MEMORY WARNING");
        // Reduce LVGL buffer if possible, stop non-essential services
    }
}
```

### Crash Recovery

Already partially implemented (crash counter in NVS). Enhancement:

```cpp
// Enhanced crash recovery in app_controller_init()
void app_controller_init(void) {
    Preferences boot_prefs;
    boot_prefs.begin("boot", false);
    uint8_t crash_count = boot_prefs.getUChar("crashes", 0);
    crash_count++;
    boot_prefs.putUChar("crashes", crash_count);
    boot_prefs.end();

    if (crash_count > 5) {
        // FULL SAFE MODE: no WiFi, no sync, no OTA
        sys_state_transition(SYS_RECOVERY);
        // Show "Safe Mode" on home screen
        // Only scale + UI run
    } else if (crash_count > 3) {
        // DEGRADED MODE: WiFi OK, no sync, no OTA
        g_wifi_safe = true;  // Still allow WiFi for manual use
        // But disable auto-sync and auto-OTA
    }

    // Clear counter after 30s of stable operation (already exists)
}
```

### Graceful WiFi Failure

```cpp
// WiFi failure should never block the main application
// The existing g_wifi_safe flag + auto_connect system handles this.
// Addition: ensure sync_service never retries endlessly

// In sync_service.cpp:
if (consecutive_transport_failures >= 5) {
    // Stop trying for 5 minutes
    transport_cooldown_until_ms = millis() + 300000;
    devlog_printf("[SYNC] 5 consecutive failures — backing off 5 min");
    consecutive_transport_failures = 0;  // Reset counter for next cycle
}
```

---

## 10. GUI Layout — Industrial Grade

### Screen Layout Template

```
┌────────────────────────── 1024 x 600 ──────────────────────────┐
│  ┌──────────────────── STATUS BAR (60px) ──────────────────┐   │
│  │  WiFi: ▊▊▊▊  |  Sync: ✓ Online  |  12:45 PM           │   │
│  └─────────────────────────────────────────────────────────┘   │
│                                                                 │
│  ┌──────────────────── MAIN CONTENT ───────────────────────┐   │
│  │                                                          │   │
│  │              [ Screen-specific content ]                 │   │
│  │                                                          │   │
│  │   Home: Weight display, invoice items, qty keypad       │   │
│  │   Settings: Config cards, OTA button, WiFi button       │   │
│  │   WiFi: Scan list with RSSI + state                     │   │
│  │   Calibration: 3-point wizard                           │   │
│  │                                                          │   │
│  └─────────────────────────────────────────────────────────┘   │
│                                                                 │
│  ┌──────────────── BOTTOM STATUS (40px) ───────────────────┐   │
│  │  ✓ Sensor Ready          |        v1.1.0 | Device: WS01 │   │
│  └─────────────────────────────────────────────────────────┘   │
└─────────────────────────────────────────────────────────────────┘
```

### Status Bar Component (shared across all screens)

```cpp
// ui/ui_status_bar.h
void ui_status_bar_create(lv_obj_t *parent);
void ui_status_bar_set_wifi(int8_t rssi);      // -1 = disconnected
void ui_status_bar_set_sync(const char *text);
void ui_status_bar_set_time(const char *hhmm);

// ui/ui_status_bar.cpp
static lv_obj_t *bar_wifi = NULL;
static lv_obj_t *bar_sync = NULL;
static lv_obj_t *bar_time = NULL;

void ui_status_bar_create(lv_obj_t *parent) {
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_set_size(bar, DISPLAY_WIDTH, 60);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_add_style(bar, &g_styles.card, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    bar_wifi = lv_label_create(bar);
    lv_obj_set_style_text_font(bar_wifi, &lv_font_montserrat_20, 0);

    bar_sync = lv_label_create(bar);
    lv_obj_set_style_text_font(bar_sync, &lv_font_montserrat_20, 0);

    bar_time = lv_label_create(bar);
    lv_obj_set_style_text_font(bar_time, &lv_font_montserrat_20, 0);
}
```

### No-Flicker Updates

```cpp
// RULE: Never delete + recreate LVGL objects for data updates.
// Always use lv_label_set_text() on existing labels.
// Only recreate objects when navigating to a new screen.

// BAD (causes flicker):
lv_obj_del(weight_label);
weight_label = lv_label_create(parent);
lv_label_set_text_fmt(weight_label, "%.1f", weight);

// GOOD (no flicker):
lv_label_set_text_fmt(weight_label, "%.1f", weight);
```

---

## 11. Implementation Priority (Phased Rollout)

### Phase 1: Fix Critical Bugs (1-2 days)
- [ ] Add OTA cooldown in `wifi_ota_task.cpp` (stops OTA spam)
- [ ] Increase WiFi/OTA task stack to 6KB
- [ ] Add per-chunk timeout + stall detection in OTA download
- [ ] Add OTA retry logic (3 attempts)
- [ ] Fix chunk size to 512 bytes

### Phase 2: System State Machine (1 day)
- [ ] Create `core/system_state.h/.cpp`
- [ ] Integrate into `app_controller.cpp` (replace scattered booleans)
- [ ] Add state guards for OTA, sync, WiFi operations

### Phase 3: WiFi Android-Like UX (2-3 days)
- [ ] Add `wifi_scan_entry_t` with RSSI + state
- [ ] Implement scan cache + cooldown
- [ ] RSSI sort in scan results
- [ ] Update `wifi_list_screen.cpp` with new row renderer
- [ ] Remove scale suspension during scan

### Phase 4: HX711 Status + UI Polish (1-2 days)
- [ ] Add `hx711_status_t` detection in `scale_task`
- [ ] Add bottom status bar to home screen
- [ ] Add top status bar component (WiFi + sync + time)

### Phase 5: Performance + Reliability (1 day)
- [ ] Adaptive WiFi task polling
- [ ] Heap monitoring
- [ ] Watchdog integration
- [ ] Replace String with static buffers in sync_service

---

## 12. Key Decisions Summary

| Decision | Choice | Why |
|----------|--------|-----|
| OTA chunk size | 512 bytes | Fits SDIO frame, avoids 0x109 errors |
| WiFi task stack | 6KB | OTA + HTTPS needs TLS buffer headroom |
| Scan cache lifetime | 15s | Fresh enough for user, avoids redundant scans |
| OTA stall timeout | 15s | Catches SDIO deadlocks before 2-min global timeout |
| OTA retries | 3 | Handles transient WiFi drops without user intervention |
| State machine | 7 states | Minimal set that covers all operational modes |
| WiFi task priority | 3 (above scale) | SDIO timing requirements trump HX711 |
| Scale task priority | 2 | HX711 tolerates 50ms jitter |
| Sync timeout | 5s per HTTP op | Prevents main loop starvation |
| Heap warning threshold | 20KB | Below this, LVGL may fail to allocate buffers |
