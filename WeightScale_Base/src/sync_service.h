#pragma once

#include "config/app_config.h"
#include <Arduino.h>

#if ENABLE_CLOUD_SYNC
void sync_service_init(void);
void sync_service_loop(void);
bool sync_service_is_busy(void);
unsigned long sync_service_last_http_ms(void);
void sync_service_pause(void);
void sync_service_resume(void);
void sync_service_set_env(bool is_prod);
bool sync_service_is_prod(void);

// Full deinit for OTA safe mode
void sync_service_deinit(void);

/* ===== Host-mediated (data-mule) sync support =====
   Used by the local HTTP server so a connected laptop app can pull pending
   data and upload it on the device's behalf. */

/* Cloud-ready JSON for the next pending invoice (same body the device would
   POST itself), or nullptr when nothing is pending. Sets *out_invoice_id to
   the invoice the payload covers. Uses an internal static buffer — call only
   from the Core-1 worker task (same as sync_service_loop) to avoid races. */
const char *sync_service_next_payload(uint32_t *out_invoice_id);

/* Mark every pending record of an invoice as synced (called after the laptop
   confirms a successful cloud upload). */
void sync_service_mark_invoice_synced(uint32_t invoice_id);

#else  /* !ENABLE_CLOUD_SYNC */

/* Stub implementations when Cloud Sync is disabled */
inline void sync_service_init(void) {}
inline void sync_service_loop(void) {}
inline bool sync_service_is_busy(void) { return false; }
inline unsigned long sync_service_last_http_ms(void) { return 0; }
inline void sync_service_pause(void) {}
inline void sync_service_resume(void) {}
inline void sync_service_set_env(bool) {}
inline bool sync_service_is_prod(void) { return false; }
inline void sync_service_deinit(void) {}

#endif  /* ENABLE_CLOUD_SYNC */
