#pragma once

#include <Arduino.h>
#include <lvgl.h>
#include "config/app_config.h"

#if ENABLE_OTA_UPDATES

enum {
    OTA_POPUP_INSTALL  = 1,
    OTA_POPUP_POSTPONE = 2,
    OTA_POPUP_SKIP     = 3,
};

typedef void (*ota_update_popup_cb_t)(int evt);

/* Show the popup on the active screen. Safe to call repeatedly; no-op if
   already visible. The caller passes the new version string for display. */
void ota_update_popup_show(const String &current_ver, const String &new_ver);

/* Dismiss the popup if visible. Safe to call when not visible. */
void ota_update_popup_dismiss(void);

bool ota_update_popup_is_visible(void);

/* Single global callback fired when the user picks one of the three actions.
   The popup auto-dismisses before the callback runs. */
void ota_update_popup_register_callback(ota_update_popup_cb_t cb);

/* Update progress while install is running (0..100). Switches the popup into
   a progress-indicator layout. Call ota_update_popup_dismiss() when done. */
void ota_update_popup_set_progress(int percent, const char *status);

#else

inline void ota_update_popup_show(const String &c, const String &n) { (void)c; (void)n; }
inline void ota_update_popup_dismiss(void) {}
inline bool ota_update_popup_is_visible(void) { return false; }
inline void ota_update_popup_register_callback(void (*cb)(int evt)) { (void)cb; }
inline void ota_update_popup_set_progress(int p, const char *s) { (void)p; (void)s; }

#endif
