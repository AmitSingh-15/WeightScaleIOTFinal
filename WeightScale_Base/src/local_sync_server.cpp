#include "config/app_config.h"

#if ENABLE_LOCAL_SYNC_SERVER

#include "local_sync_server.h"
#include "sync_service.h"
#include "storage_service.h"
#include "ota_service.h"
#include "devlog.h"

#include <Arduino.h>
#include <WebServer.h>

static WebServer s_server(LOCAL_SYNC_SERVER_PORT);
static bool      s_started = false;

/* millis() of the last request from the laptop's MFA service. Used to show a
   "PC Sync" indicator on the home screen while the host is actively talking. */
static volatile unsigned long s_last_request_ms = 0;

static inline void note_host_request(void) { s_last_request_ms = millis(); }

bool local_sync_server_host_connected(void)
{
    return s_last_request_ms != 0 &&
           (millis() - s_last_request_ms) < HOST_CONNECTED_TIMEOUT_MS;
}

/* GET /info — identity + how much is waiting, so the laptop can decide what to
   do and which cloud environment to post to. */
static void handle_info(void)
{
    note_host_request();
    char devname[64] = {0};
    storage_load_device_name(devname, sizeof(devname));

    /* The TRUE number of records /sync/next can serve = unsynced entries in the
       rec_<i> store (what build_payload iterates). The "pending" NVS counter can
       drift from this, so report the real one as `pending`. */
    uint32_t rec_count = storage_get_record_count();
    uint32_t unsynced = 0;
    for (uint32_t i = 0; i < rec_count; i++) {
        invoice_record_t rec;
        if (storage_get_record_by_index(i, &rec) && !rec.synced) unsynced++;
    }

    char buf[360];
    snprintf(buf, sizeof(buf),
        "{\"deviceId\":\"%lu\",\"deviceName\":\"%s\",\"env\":\"%s\","
        "\"pending\":%lu,\"recCount\":%lu,\"storedPending\":%lu,\"fw\":\"%s\"}",
        (unsigned long)storage_load_device_id(),
        devname,
        sync_service_is_prod() ? "prod" : "dev",
        (unsigned long)unsynced,
        (unsigned long)rec_count,
        (unsigned long)storage_get_pending_count(),
        ota_service_current_version().c_str());

    s_server.send(200, "application/json", buf);
}

/* GET /sync/next — the next pending invoice as the exact JSON the cloud bulk
   API expects. 204 when nothing is pending. The invoice id is also returned in
   a header so the caller can ack precisely without re-parsing. */
static void handle_next(void)
{
    note_host_request();
    uint32_t invoice_id = 0;
    const char *payload = sync_service_next_payload(&invoice_id);

    if (payload == nullptr || payload[0] == '\0') {
        s_server.send(204, "application/json", "");
        return;
    }
    s_server.sendHeader("X-Invoice-Id", String((unsigned long)invoice_id));
    s_server.send(200, "application/json", payload);
}

/* POST /sync/ack?invoice=<id> — laptop confirms the cloud accepted the invoice;
   mark its records synced so they aren't served again. */
static void handle_ack(void)
{
    note_host_request();
    if (!s_server.hasArg("invoice")) {
        s_server.send(400, "application/json", "{\"error\":\"missing invoice\"}");
        return;
    }
    uint32_t invoice_id = (uint32_t)strtoul(s_server.arg("invoice").c_str(), nullptr, 10);
    if (invoice_id == 0) {
        s_server.send(400, "application/json", "{\"error\":\"bad invoice\"}");
        return;
    }
    sync_service_mark_invoice_synced(invoice_id);
    s_server.send(200, "application/json", "{\"acked\":true}");
}

void local_sync_server_init(void)
{
    if (s_started) return;

    s_server.on("/info",      HTTP_GET,  handle_info);
    s_server.on("/sync/next", HTTP_GET,  handle_next);
    s_server.on("/sync/ack",  HTTP_POST, handle_ack);
    s_server.onNotFound([](){ s_server.send(404, "application/json", "{\"error\":\"not found\"}"); });
    s_server.begin();

    s_started = true;
    devlog_printf("[LSYNC] Local sync server listening on :%d", LOCAL_SYNC_SERVER_PORT);
}

void local_sync_server_handle(void)
{
    if (s_started) s_server.handleClient();
}

#endif /* ENABLE_LOCAL_SYNC_SERVER */
