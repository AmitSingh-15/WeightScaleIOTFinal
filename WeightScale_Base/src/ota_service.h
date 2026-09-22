#pragma once
#include <Arduino.h>
#include "app_config.h"

typedef void (*ota_display_cb_t)(const String &msg);
typedef void (*ota_progress_cb_t)(int percent);

#if ENABLE_OTA_UPDATES

/* ===== Original API ===== */
void   ota_service_init(void);
void   ota_service_check_and_update(void);              /* version-check + install in one call */
void   ota_service_set_display_callback(ota_display_cb_t cb);
void   ota_service_set_progress_callback(ota_progress_cb_t cb);
String ota_service_stored_version(void);
String ota_service_current_version(void);
bool   ota_service_is_busy(void);

/* ===== Auto-update API (background polling + popup flow) =====
   The wifi/ota task periodically calls check_remote_version() while idle
   and connected; if a newer-than-installed version is available (and not
   user-skipped or postponed), it sets the pending state. The app controller
   polls has_pending_update() and shows the update popup when the device
   is idle on the home screen. */

/* Fetch version.txt only (no download). Returns true when a newer version
   is available AND not skipped AND past postpone window. On success, the
   pending state is set so has_pending_update() / pending_version() return
   the new value. */
bool   ota_service_check_remote_version(void);

bool   ota_service_has_pending_update(void);
String ota_service_pending_version(void);
void   ota_service_clear_pending(void);

/* User actions from the popup */
void   ota_service_postpone(void);                      /* in-memory, until reboot or 24h */
void   ota_service_skip_version(const String &ver);     /* persisted in NVS */
bool   ota_service_is_skipped(const String &ver);

/* Boot-time rollback handling: call once when the device has run stably
   for OTA_MARK_VALID_UPTIME_MS to confirm the running image is good.
   Safe to call repeatedly; only the first call has effect. */
void   ota_service_mark_running_valid(void);

/* ===== C6 / Wi-Fi co-processor firmware (ESP-Hosted slave) ===== */

/* Live firmware version reported by the C6 over ESP-Hosted ("M.N.P", or
   "" if the link is down / not yet up). */
String ota_service_wifi_fw_version(void);

/* Fetch firmware/wifi/wifi_version.txt and compare against the running C6
   firmware. Returns true when the published C6 firmware is newer. Called by
   the auto-version-check path; result is folded into has_pending_update(). */
bool   ota_service_wifi_fw_update_available(void);

/* Download network_adapter.bin and stream it to the C6 via the ESP-Hosted
   slave-OTA APIs, then activate it. MUST run inside OTA safe mode (scale +
   LVGL + sync paused) — it saturates the SDIO bus. On success the host is
   rebooted so the SDIO link re-syncs cleanly (Espressif's guidance); the P4
   image is then re-checked on the next boot. Returns true if an update was
   installed (device reboots and does not return), false if up-to-date or
   the update failed. */
bool   ota_service_update_wifi_fw(void);

/* Update the C6 from the bundled 'c6fw' flash partition (no network/TLS).
   Caller must disconnect Wi-Fi first (keep the SDIO transport up) so the
   transfer runs under light SDIO load. Reboots on success; returns false on
   failure (e.g. no bundled image flashed). */
bool   ota_service_update_c6_from_partition(void);

#else

/* Stubs when OTA disabled */
inline void   ota_service_init(void) {}
inline void   ota_service_check_and_update(void) {}
inline void   ota_service_set_display_callback(ota_display_cb_t cb) { (void)cb; }
inline void   ota_service_set_progress_callback(ota_progress_cb_t cb) { (void)cb; }
inline String ota_service_stored_version(void) { return ""; }
inline String ota_service_current_version(void) { return ""; }
inline bool   ota_service_is_busy(void) { return false; }

inline bool   ota_service_check_remote_version(void) { return false; }
inline bool   ota_service_has_pending_update(void) { return false; }
inline String ota_service_pending_version(void) { return ""; }
inline void   ota_service_clear_pending(void) {}
inline void   ota_service_postpone(void) {}
inline void   ota_service_skip_version(const String &ver) { (void)ver; }
inline bool   ota_service_is_skipped(const String &ver) { (void)ver; return false; }
inline void   ota_service_mark_running_valid(void) {}
inline String ota_service_wifi_fw_version(void) { return ""; }
inline bool   ota_service_wifi_fw_update_available(void) { return false; }
inline bool   ota_service_update_wifi_fw(void) { return false; }
inline bool   ota_service_update_c6_from_partition(void) { return false; }

#endif
