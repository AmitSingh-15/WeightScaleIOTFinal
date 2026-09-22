#pragma once
#include "config/app_config.h"

/**
 * @file local_sync_server.h
 * @brief Plain-HTTP server exposing pending records for host-mediated sync.
 *
 * When the device has no internet of its own, a laptop running the MFA service
 * pulls the pending records over the local USB-NCM link and uploads them to the
 * cloud. The device does NO cloud networking and NO TLS — it just serves local
 * data, which sidesteps the on-device TLS/AES memory limits entirely.
 *
 * Endpoints (HTTP, port LOCAL_SYNC_SERVER_PORT):
 *   GET  /info        -> {deviceId, deviceName, env, pending, fw}
 *   GET  /sync/next   -> next pending invoice as cloud-ready JSON, or 204
 *                        (also returns the invoice id in the X-Invoice-Id header)
 *   POST /sync/ack?invoice=<id> -> mark that invoice's records synced
 *
 * Init once; call _handle() from the Core-1 worker loop (same task as
 * sync_service_loop so the shared payload buffer is never raced).
 */

#if ENABLE_LOCAL_SYNC_SERVER

void local_sync_server_init(void);
void local_sync_server_handle(void);

/* True while the laptop's MFA service has made a request recently (i.e. it's
   actively connected and draining records over USB). Drives the home-screen
   "PC Sync" indicator. */
bool local_sync_server_host_connected(void);

#else

inline void local_sync_server_init(void) {}
inline void local_sync_server_handle(void) {}
inline bool local_sync_server_host_connected(void) { return false; }

#endif
