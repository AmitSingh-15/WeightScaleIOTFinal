#include "config/app_config.h"

#if ENABLE_OTA_UPDATES

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Update.h>
#include <Preferences.h>
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"   /* bundled C6 firmware read from the 'c6fw' partition */
#include "ota_service.h"
#include "home_screen.h"
#include "wifi_service.h"
#include "usb_net_service.h"   /* net_is_online() — Wi-Fi OR USB backup */
#include "devlog.h"

#if ENABLE_WIFI_FW_OTA
/* ESP-Hosted host API: slave-OTA (begin/write/end/activate) +
   coprocessor firmware version. Header is fully extern "C" guarded. */
#include "esp_hosted.h"
#endif

/* ===== Auto-update state ===== */
static String   g_pending_version;
static bool     g_has_pending = false;
static uint64_t g_postpone_until_ms = 0;   /* millis() value; 0 = no postpone */
static bool     g_rollback_marked_valid = false;

static void ota_log_heap(const char *tag)
{
    size_t int_free  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t int_max   = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t dma_free  = heap_caps_get_free_size(MALLOC_CAP_DMA);
    size_t dma_max   = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
    /* Serial.printf so it's visible without dev logging enabled — this is the
       key diagnostic for the hardware-AES DMA allocation failures. */
    Serial.printf("[OTA-HEAP %s] INT free=%u max=%u | DMA free=%u max=%u\n",
                  tag, (unsigned)int_free, (unsigned)int_max,
                  (unsigned)dma_free, (unsigned)dma_max);
}

/* ===== Hardware-AES DMA anti-fragmentation reserve =====
   The TLS handshake's hardware-AES needs small CONTIGUOUS internal DMA-capable
   allocations (descriptor array + alignment buffers). On this RAM-tight P4 those
   fail intermittently once internal DMA RAM is fragmented — which is exactly why
   OTA/sync "works sometimes". We grab a contiguous internal-DMA block early at
   boot (while RAM is unfragmented) and hold it, then RELEASE it right before each
   TLS handshake so AES has a guaranteed contiguous hole, and reclaim it after. */
#define OTA_AES_DMA_RESERVE_BYTES (24 * 1024)
#define OTA_TLS_MAX_RETRIES       4
static void *g_aes_dma_reserve = NULL;

static void ota_dma_reserve_acquire(void)
{
    if (!g_aes_dma_reserve) {
        g_aes_dma_reserve = heap_caps_malloc(OTA_AES_DMA_RESERVE_BYTES,
                                             MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    }
}

/* Free the reserve so the next TLS handshake's AES allocs have a contiguous
   internal-DMA hole to use. */
static void ota_dma_reserve_release(void)
{
    if (g_aes_dma_reserve) {
        heap_caps_free(g_aes_dma_reserve);
        g_aes_dma_reserve = NULL;
    }
}

/* HTTPS GET with retry + the DMA reserve released for the duration. Returns the
   HTTP code; body (if 200) is copied into out_body. Retries ride out the
   intermittent AES-DMA fragmentation failures. */
static int ota_https_get_retry(const char *url, String *out_body)
{
    int code = -1;
    ota_dma_reserve_release();   /* free the contiguous hole for AES */
    for (int attempt = 0; attempt < OTA_TLS_MAX_RETRIES; attempt++) {
        ota_log_heap(attempt == 0 ? "tls-try" : "tls-retry");
        {
            WiFiClientSecure client;
            client.setInsecure();
            client.setTimeout(OTA_HTTP_TIMEOUT_MS / 1000);
            HTTPClient http;
            http.begin(client, url);
            http.setTimeout(OTA_HTTP_TIMEOUT_MS);
            code = http.GET();
            if (code == 200 && out_body) {
                *out_body = http.getString();
            }
            http.end();
        }   /* client/http destruct here, releasing mbedTLS state before retry */
        if (code == 200) break;
        devlog_printf("[OTA] TLS GET attempt %d failed: %d", attempt + 1, code);
        delay(400);   /* let transient Wi-Fi/SDIO DMA settle before retrying */
    }
    ota_dma_reserve_acquire();   /* take the hole back */
    return code;
}

// ================= STATE =================
static bool ota_busy = false;
static unsigned long last_ota_check = 0;

// ================= CALLBACKS =================
static ota_display_cb_t display_cb = nullptr;
static ota_progress_cb_t progress_cb = nullptr;

// ================= API =================
void ota_service_set_display_callback(ota_display_cb_t cb)
{
    display_cb = cb;
}

void ota_service_set_progress_callback(ota_progress_cb_t cb)
{
    progress_cb = cb;
}

bool ota_service_is_busy(void)
{
    return ota_busy;
}

// ================= VERSION =================
#define OTA_VERSION "2.2.19"
/* Per-hardware-revision OTA channel. v1.0 and v1.1 boards need DIFFERENT
   binaries (different SDIO Wi-Fi wiring) — serving one Weights.bin to both
   would brick Wi-Fi on the mismatched half of the fleet. The v1.1 build pulls
   from a /v11 sub-path; the v1.0 path is unchanged so the existing fleet and
   server layout are unaffected. Publish the v1.1 build to firmware/v11/. */
#if CROWPANEL_HW_V11
#define OTA_VERSION_URL "https://raw.githubusercontent.com/AmitSingh-15/WeightScaleIOTFinal/main/firmware/v11/version.txt"
#define OTA_BIN_URL "https://raw.githubusercontent.com/AmitSingh-15/WeightScaleIOTFinal/main/firmware/v11/Weights.bin"
#else
#define OTA_VERSION_URL "https://raw.githubusercontent.com/AmitSingh-15/WeightScaleIOTFinal/main/firmware/version.txt"
#define OTA_BIN_URL "https://raw.githubusercontent.com/AmitSingh-15/WeightScaleIOTFinal/main/firmware/Weights.bin"
#endif

#if ENABLE_WIFI_FW_OTA
/* C6 / Wi-Fi co-processor firmware = esphome's prebuilt ESP-Hosted slave image
   (network_adapter_esp32c6.bin from esphome/esp-hosted-firmware releases — the
   same binary the mverch67/crowpanel-advanced-p4-c6-upgrade project uses).
   We mirror it into our own repo so raw.githubusercontent serves it with no
   redirect and we control rollout via wifi_version.txt.

   The slave image is identical for v1.0 and v1.1 boards — the SDIO wiring
   difference is host-side only — so a single shared path serves the whole
   fleet (no /v11 split).

   To publish a new C6 version (see bin/download_c6_fw.sh in the mverch67 repo):
     1. TAG=v2.12.9   # or the current esphome release tag
     2. curl -L -o network_adapter_esp32c6.bin \
          https://esphome.github.io/esp-hosted-firmware/$TAG/network_adapter_esp32c6.bin
     3. copy it to  firmware/wifi/network_adapter_esp32c6.bin
        and write   firmware/wifi/wifi_version.txt  containing  2.12.9
     4. commit + push. */
#define OTA_WIFI_FW_VERSION_URL "https://raw.githubusercontent.com/AmitSingh-15/WeightScaleIOTFinal/main/firmware/wifi/wifi_version.txt"
#define OTA_WIFI_FW_BIN_URL     "https://raw.githubusercontent.com/AmitSingh-15/WeightScaleIOTFinal/main/firmware/wifi/network_adapter_esp32c6.bin"
#endif

static Preferences prefs;

// ================= HELPERS =================
static bool wait_for_wifi_settle(int timeout_ms)
{
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        /* USB backup is a wired link — no RF settle needed; ready immediately. */
        if (usb_net_service_is_up()) {
            return true;
        }
        if (wifi_service_state() == WIFI_CONNECTED) {
            unsigned long connected_ms = wifi_service_connected_since_ms();
            if (connected_ms != 0 && (millis() - connected_ms) >= OTA_WIFI_SETTLE_MS) {
                devlog_printf("[OTA] WiFi settled");
                return true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(200));
        elapsed += 200;
    }
    return false;
}

static String get_stored_version()
{
    prefs.begin("ota", true);
    String ver = prefs.getString("version", "");
    prefs.end();
    return ver;
}

static void save_version(const String &ver)
{
    prefs.begin("ota", false);
    prefs.putString("version", ver);
    prefs.end();
}

// ================= VERSION COMPARE =================
static bool is_newer_version(String remote)
{
    remote.trim();

    int rM, rN, rP;
    int lM, lN, lP;

    if (sscanf(remote.c_str(), "%d.%d.%d", &rM, &rN, &rP) != 3) {
        devlog_printf("[OTA] Invalid remote version");
        return false;
    }

    String current = get_stored_version();
    current.trim();

    if (current.length() == 0) return true;

    if (sscanf(current.c_str(), "%d.%d.%d", &lM, &lN, &lP) != 3) {
        devlog_printf("[OTA] Invalid local version -> force update");
        return true;
    }

    if (rM != lM) return rM > lM;
    if (rN != lN) return rN > lN;
    return rP > lP;
}

// ================= AUTO-UPDATE: skip list (persisted) =================
static bool is_version_skipped(const String &ver)
{
    prefs.begin("ota", true);
    String skipped = prefs.getString("skip_ver", "");
    prefs.end();
    skipped.trim();
    return skipped.length() > 0 && skipped == ver;
}

static void save_skipped_version(const String &ver)
{
    prefs.begin("ota", false);
    prefs.putString("skip_ver", ver);
    prefs.end();
}

// ================= DOWNLOAD WITH RETRY =================
static bool ota_download_firmware(int totalSize)
{
    /* Range-chunked download: fetch the image in small HTTP Range pieces, each a
       short TLS GET (like the version check that works reliably). One sustained
       transfer made the host SDIO streaming RX buffer demand a huge CONTIGUOUS
       DMA block it couldn't get under fragmentation (sdio_rx_get_buffer assert).
       Small per-chunk transfers keep the SDIO burst small, so it never OOMs; and
       each chunk is staged in PSRAM so a failed chunk re-fetches cleanly without
       corrupting the sequential (non-rewindable) Update stream. */
    ota_dma_reserve_release();

    /* Authoritative size from a tiny ranged probe ("Content-Range: bytes 0-0/<total>"). */
    int total = totalSize;
    {
        WiFiClientSecure client;
        client.setInsecure();
        client.setTimeout(OTA_HTTP_TIMEOUT_MS / 1000);
        HTTPClient http;
        const char *hk[] = { "Content-Range" };
        http.begin(client, OTA_BIN_URL);
        http.collectHeaders(hk, 1);
        http.setTimeout(OTA_HTTP_TIMEOUT_MS);
        http.addHeader("Range", "bytes=0-0");
        int code = http.GET();
        if (code == 206) {
            String cr = http.header("Content-Range");
            int slash = cr.lastIndexOf('/');
            if (slash >= 0) total = cr.substring(slash + 1).toInt();
        } else if (code == 200) {
            total = http.getSize();   /* server ignored Range */
        } else {
            devlog_printf("[OTA] size probe HTTP %d", code);
        }
        http.end();
    }
    if (total <= 0) {
        devlog_printf("[OTA] Could not determine firmware size");
        ota_dma_reserve_acquire();
        return false;
    }

    if (!Update.begin(total)) {
        devlog_printf("[OTA] Update.begin(%d) failed", total);
        ota_dma_reserve_acquire();
        return false;
    }
    devlog_printf("[OTA] Range download: %d bytes in %d-byte chunks", total, OTA_RANGE_CHUNK);
    ota_log_heap("before range download");
    if (display_cb) display_cb("OTA: Downloading...");

    /* Stage each range in PSRAM (plentiful) — keeps internal DMA RAM free and
       lets a failed chunk be re-fetched without touching the Update stream. */
    uint8_t *rb = (uint8_t *) heap_caps_malloc(OTA_RANGE_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rb) rb = (uint8_t *) malloc(OTA_RANGE_CHUNK);
    if (!rb) {
        devlog_printf("[OTA] range buffer alloc failed");
        Update.abort();
        ota_dma_reserve_acquire();
        return false;
    }

    int written = 0;
    int lastPct = -1;
    bool ok = true;

    while (written < total) {
        int want = total - written;
        if (want > OTA_RANGE_CHUNK) want = OTA_RANGE_CHUNK;
        int end = written + want - 1;

        /* Fetch this range fully into PSRAM, retrying the whole range on failure. */
        bool got_range = false;
        for (int rtry = 0; rtry < OTA_MAX_RETRIES && !got_range; rtry++) {
            if (rtry > 0) vTaskDelay(pdMS_TO_TICKS(800));
            if (!net_is_online()) wait_for_wifi_settle(15000);

            WiFiClientSecure client;
            client.setInsecure();
            client.setTimeout(OTA_HTTP_TIMEOUT_MS / 1000);
            HTTPClient http;
            http.begin(client, OTA_BIN_URL);
            http.setTimeout(OTA_HTTP_TIMEOUT_MS);
            char range[48];
            snprintf(range, sizeof(range), "bytes=%d-%d", written, end);
            http.addHeader("Range", range);
            int code = http.GET();
            if (code != 206 && code != 200) {
                devlog_printf("[OTA] range %d-%d HTTP %d", written, end, code);
                http.end();
                continue;
            }
            WiFiClient *stream = http.getStreamPtr();
            int got = 0;
            unsigned long last_ms = millis();
            while (got < want) {
                if ((millis() - last_ms) > OTA_STALL_TIMEOUT_MS) break;
                int avail = stream->available();
                if (avail <= 0) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
                int n = want - got;
                if (n > avail) n = avail;
                int len = stream->readBytes(rb + got, n);
                if (len <= 0) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
                got += len;
                last_ms = millis();
            }
            http.end();
            if (got == want) got_range = true;
            else devlog_printf("[OTA] range %d incomplete (%d/%d)", written, got, want);
        }
        if (!got_range) { ok = false; break; }

        /* Range fully buffered — commit to flash (CPU reads PSRAM, writes flash). */
        if (Update.write(rb, want) != (size_t)want) {
            devlog_printf("[OTA] flash write error at %d", written);
            ok = false;
            break;
        }
        written += want;

        int pct = written * 100 / total;
        if (pct >= lastPct + 2) {
            lastPct = pct;
            if (progress_cb) progress_cb(pct);
            if (pct % 10 == 0) devlog_printf("[OTA] %d%% (%d/%d)", pct, written, total);
        }
        vTaskDelay(pdMS_TO_TICKS(OTA_CHUNK_DELAY_MS));
    }

    free(rb);
    ota_dma_reserve_acquire();

    if (ok && written >= total && Update.end(true)) {
        devlog_printf("[OTA] Range download + verify SUCCESS");
        return true;
    }
    Update.abort();
    devlog_printf("[OTA] Download failed (%d/%d)", written, total);
    return false;
}

// ================= C6 / WIFI CO-PROCESSOR FIRMWARE OTA =================
#if ENABLE_WIFI_FW_OTA

/* Remote C6 version flagged newer by the most recent availability check —
   used to build the pending-update label for the popup. */
static String g_wifi_fw_pending_remote;

/* Read the live firmware version reported by the C6 over ESP-Hosted.
   Returns false when the link can't report it (link down / not yet up). */
static bool wifi_fw_read_current(int &maj, int &min, int &pat)
{
    esp_hosted_coprocessor_fwver_t v = {};
    if (esp_hosted_get_coprocessor_fwversion(&v) != ESP_OK) {
        return false;
    }
    maj = (int)v.major1;
    min = (int)v.minor1;
    pat = (int)v.patch1;
    return true;
}

String ota_service_wifi_fw_version(void)
{
    int M, N, P;
    if (!wifi_fw_read_current(M, N, P)) return "";
    char buf[24];
    snprintf(buf, sizeof(buf), "%d.%d.%d", M, N, P);
    return String(buf);
}

/* remote > current ? Returns false if we can't read the current C6 version —
   we never flash the co-processor over a link we can't even query. */
static bool wifi_fw_is_newer(String remote)
{
    remote.trim();

    int rM, rN, rP;
    if (sscanf(remote.c_str(), "%d.%d.%d", &rM, &rN, &rP) != 3) {
        devlog_printf("[OTA-C6] Invalid remote version '%s'", remote.c_str());
        return false;
    }

    int lM, lN, lP;
    if (!wifi_fw_read_current(lM, lN, lP)) {
        devlog_printf("[OTA-C6] Cannot read C6 version — skipping");
        return false;
    }

    devlog_printf("[OTA-C6] Remote: %d.%d.%d, C6: %d.%d.%d", rM, rN, rP, lM, lN, lP);

    if (rM != lM) return rM > lM;
    if (rN != lN) return rN > lN;
    return rP > lP;
}

bool ota_service_wifi_fw_update_available(void)
{
    String remote;
    {
        WiFiClientSecure client;
        client.setInsecure();
        client.setTimeout(OTA_HTTP_TIMEOUT_MS / 1000);

        HTTPClient http;
        http.begin(client, OTA_WIFI_FW_VERSION_URL);
        http.setTimeout(OTA_HTTP_TIMEOUT_MS);
        int code = http.GET();

        if (code != 200) {
            devlog_printf("[OTA-C6] Version fetch failed: %d", code);
            http.end();
            return false;
        }
        remote = http.getString();
        http.end();
    }
    remote.trim();

    if (remote.length() == 0 || !wifi_fw_is_newer(remote)) {
        return false;
    }

    g_wifi_fw_pending_remote = remote;
    return true;
}

/* One full begin→stream→end pass. The slave writes each chunk to its inactive
   OTA partition while still running the active one, so Wi-Fi (which rides the
   same SDIO link) stays up during the transfer. Returns true on a verified
   image; on any failure the session is closed so a retry can begin() fresh. */
static bool wifi_fw_stream_attempt(void)
{
    ota_log_heap("C6 before connect");

    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(OTA_HTTP_TIMEOUT_MS / 1000);

    HTTPClient http;
    http.begin(client, OTA_WIFI_FW_BIN_URL);
    http.setTimeout(OTA_HTTP_TIMEOUT_MS);
    int code = http.GET();
    if (code != 200) {
        devlog_printf("[OTA-C6] HTTP %d", code);
        http.end();
        return false;
    }

    int totalSize = http.getSize();
    if (totalSize <= 0) {
        devlog_printf("[OTA-C6] No Content-Length");
        http.end();
        return false;
    }

    if (esp_hosted_slave_ota_begin() != ESP_OK) {
        devlog_printf("[OTA-C6] slave_ota_begin failed");
        http.end();
        return false;
    }

    WiFiClient *stream = http.getStreamPtr();
    uint8_t buf[OTA_WIFI_FW_CHUNK_SIZE];
    int written = 0;
    int lastPct = -1;
    unsigned long last_progress_ms = millis();
    bool ok = true;

    if (display_cb) display_cb("WiFi FW: Updating...");

    while (written < totalSize) {
        if ((millis() - last_progress_ms) > OTA_STALL_TIMEOUT_MS) {
            devlog_printf("[OTA-C6] STALL at %d/%d", written, totalSize);
            ok = false;
            break;
        }

        int avail = stream->available();
        if (avail <= 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        int toRead = (avail < OTA_WIFI_FW_CHUNK_SIZE) ? avail : OTA_WIFI_FW_CHUNK_SIZE;
        int len = stream->readBytes(buf, toRead);
        if (len <= 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (esp_hosted_slave_ota_write(buf, (uint32_t)len) != ESP_OK) {
            devlog_printf("[OTA-C6] slave_ota_write failed at %d", written);
            ok = false;
            break;
        }

        written += len;
        last_progress_ms = millis();

        int pct = written * 100 / totalSize;
        if (pct >= lastPct + 2) {
            lastPct = pct;
            if (progress_cb) progress_cb(pct);
            if (pct % 10 == 0) {
                devlog_printf("[OTA-C6] %d%% (%d/%d)", pct, written, totalSize);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(OTA_WIFI_FW_CHUNK_DELAY_MS));
    }

    http.end();

    if (!ok || written < totalSize) {
        esp_hosted_slave_ota_end();   /* close the aborted session; result ignored */
        devlog_printf("[OTA-C6] Transfer incomplete (ok=%d %d/%d)", ok, written, totalSize);
        return false;
    }

    if (esp_hosted_slave_ota_end() != ESP_OK) {
        devlog_printf("[OTA-C6] slave_ota_end (verify) failed");
        return false;
    }
    return true;
}

bool ota_service_update_wifi_fw(void)
{
    if (!net_is_online()) {
        devlog_printf("[OTA-C6] No network (Wi-Fi/USB)");
        return false;
    }

    if (!ota_service_wifi_fw_update_available()) {
        devlog_printf("[OTA-C6] C6 firmware up to date");
        return false;
    }

    String target = g_wifi_fw_pending_remote;
    devlog_printf("[OTA-C6] Updating C6 firmware -> %s", target.c_str());
    if (display_cb) display_cb("WiFi FW: Preparing...");

    bool ok = false;
    for (int attempt = 0; attempt < OTA_MAX_RETRIES && !ok; attempt++) {
        if (attempt > 0) {
            devlog_printf("[OTA-C6] Retry %d/%d", attempt + 1, OTA_MAX_RETRIES);
            vTaskDelay(pdMS_TO_TICKS(3000));
            if (!wait_for_wifi_settle(15000)) {
                devlog_printf("[OTA-C6] WiFi not available for retry");
                break;
            }
        }
        ok = wifi_fw_stream_attempt();
    }

    if (!ok) {
        devlog_printf("[OTA-C6] FAILED after retries");
        if (display_cb) display_cb("WiFi FW: Update failed");
        return false;
    }

    /* Activate the freshly written image. Only slave FW >= ~2.6.0 implements
       this RPC; on older firmware it returns an error and the new image boots
       on the next reset anyway, so a non-OK result is tolerated. */
    esp_err_t aerr = esp_hosted_slave_ota_activate();
    if (aerr != ESP_OK) {
        devlog_printf("[OTA-C6] activate: %s (older slave FW may not need it)",
                      esp_err_to_name(aerr));
    }

    devlog_printf("[OTA-C6] SUCCESS — C6 now %s. Rebooting host to re-sync SDIO.",
                  target.c_str());
    if (display_cb) display_cb("WiFi FW updated. Rebooting...");
    if (progress_cb) progress_cb(100);

    /* Clear any pending state and reboot the host so the SDIO link re-syncs
       cleanly (Espressif's guidance). The P4 image is re-checked next boot. */
    g_has_pending = false;
    g_pending_version = "";
    vTaskDelay(pdMS_TO_TICKS(2000));
    ESP.restart();
    return true;  /* unreachable */
}

/* ===== C6 firmware update from a bundled flash partition (no network/TLS) =====
   Reads network_adapter_esp32c6.bin from the raw 'c6fw' partition (layout:
   [4-byte little-endian size][image bytes]) and streams it to the C6 over SDIO
   via the esp_hosted slave-OTA API. This is the reliable path to fix the
   host(2.12)/slave(2.3) version mismatch: the image is already on flash (no TLS
   / AES), and when the caller has quiesced Wi-Fi the SDIO link is under light
   load so the transfer completes even on the buggy old slave. Reboots the host
   on success so the SDIO link re-syncs. Returns false on failure.
   Call with Wi-Fi disconnected but the ESP-Hosted SDIO transport still up. */
bool ota_service_update_c6_from_partition(void)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "c6fw");
    if (!part) {
        devlog_printf("[OTA-C6FS] 'c6fw' partition not found");
        if (display_cb) display_cb("C6 FW: image missing");
        return false;
    }

    uint32_t img_size = 0;
    if (esp_partition_read(part, 0, &img_size, sizeof(img_size)) != ESP_OK) {
        devlog_printf("[OTA-C6FS] header read failed");
        return false;
    }
    if (img_size == 0 || img_size == 0xFFFFFFFFu || img_size > part->size - 4) {
        devlog_printf("[OTA-C6FS] no valid bundled C6 image (size=%lu)",
                      (unsigned long)img_size);
        if (display_cb) display_cb("C6 FW: image missing");
        return false;
    }

    devlog_printf("[OTA-C6FS] Bundled C6 image: %lu bytes", (unsigned long)img_size);
    ota_log_heap("C6FS begin");

    if (esp_hosted_slave_ota_begin() != ESP_OK) {
        devlog_printf("[OTA-C6FS] slave_ota_begin failed");
        if (display_cb) display_cb("C6 FW: begin failed");
        return false;
    }

    if (display_cb) display_cb("C6 FW: Updating...");
    uint8_t buf[OTA_WIFI_FW_CHUNK_SIZE];
    uint32_t off = 0;
    int lastPct = -1;
    bool ok = true;

    while (off < img_size) {
        uint32_t len = img_size - off;
        if (len > sizeof(buf)) len = sizeof(buf);
        if (esp_partition_read(part, 4 + off, buf, len) != ESP_OK) {
            devlog_printf("[OTA-C6FS] partition read failed at %lu", (unsigned long)off);
            ok = false;
            break;
        }
        if (esp_hosted_slave_ota_write(buf, len) != ESP_OK) {
            devlog_printf("[OTA-C6FS] slave_ota_write failed at %lu", (unsigned long)off);
            ok = false;
            break;
        }
        off += len;
        int pct = (int)(off * 100 / img_size);
        if (pct >= lastPct + 2) {
            lastPct = pct;
            if (progress_cb) progress_cb(pct);
            if (pct % 10 == 0)
                devlog_printf("[OTA-C6FS] %d%% (%lu/%lu)", pct,
                              (unsigned long)off, (unsigned long)img_size);
        }
        vTaskDelay(pdMS_TO_TICKS(OTA_WIFI_FW_CHUNK_DELAY_MS));
    }

    if (!ok) {
        esp_hosted_slave_ota_end();   /* close the aborted session */
        if (display_cb) display_cb("C6 FW: transfer failed");
        return false;
    }
    if (esp_hosted_slave_ota_end() != ESP_OK) {
        devlog_printf("[OTA-C6FS] slave_ota_end (verify) failed");
        if (display_cb) display_cb("C6 FW: verify failed");
        return false;
    }

    esp_err_t aerr = esp_hosted_slave_ota_activate();
    if (aerr != ESP_OK) {
        devlog_printf("[OTA-C6FS] activate: %s (older slave may not need it)",
                      esp_err_to_name(aerr));
    }

    devlog_printf("[OTA-C6FS] SUCCESS — rebooting host to re-sync SDIO");
    if (display_cb) display_cb("C6 updated. Rebooting...");
    if (progress_cb) progress_cb(100);
    vTaskDelay(pdMS_TO_TICKS(2000));
    ESP.restart();
    return true;  /* unreachable */
}

#endif  /* ENABLE_WIFI_FW_OTA */

// ================= PUBLIC VERSION API =================
String ota_service_stored_version(void)
{
    return get_stored_version();
}

String ota_service_current_version(void)
{
    return String(OTA_VERSION);
}

// ================= INIT =================
void ota_service_init(void)
{
    if (get_stored_version() == "") {
        save_version(OTA_VERSION);
    }
    /* Grab the AES anti-fragmentation reserve now, early in boot, while a
       contiguous internal-DMA block is still available. */
    ota_dma_reserve_acquire();
    Serial.printf("[OTA] AES DMA reserve %s (%d bytes)\n",
                  g_aes_dma_reserve ? "acquired" : "FAILED", OTA_AES_DMA_RESERVE_BYTES);
    ota_log_heap("init");
}

// ================= OTA MAIN =================
void ota_service_check_and_update(void)
{
    devlog_printf("[OTA] Checking...");

    if (ota_busy) {
        devlog_printf("[OTA] Already running");
        if (display_cb) display_cb("OTA: Already running");
        return;
    }

    if (millis() - last_ota_check < OTA_CHECK_INTERVAL_MS) {
        devlog_printf("[OTA] Cooldown active");
        if (display_cb) display_cb("OTA: Wait 30s before retry");
        return;
    }

    last_ota_check = millis();
    ota_busy = true;

    if (!wait_for_wifi_settle(15000)) {
        devlog_printf("[OTA] WiFi not available");
        if (display_cb) display_cb("OTA: WiFi offline");
        ota_busy = false;
        return;
    }

#if ENABLE_WIFI_FW_OTA
    // ===== C6 FIRST =====
    // If the Wi-Fi co-processor firmware is outdated, update it before the host
    // image. update_wifi_fw() reboots on success (and does not return), so the
    // host re-checks its own image on the next boot — one controller per cycle.
    // On failure or when already current it returns false and we fall through
    // to the host update.
    ota_service_update_wifi_fw();
#endif

    // ===== VERSION FETCH ===== (retry + AES-DMA reserve release)
    String remote;
    {
        ota_log_heap("before version fetch");
        int code = ota_https_get_retry(OTA_VERSION_URL, &remote);
        if (code != 200) {
            devlog_printf("[OTA] Version fetch failed after retries: %d", code);
            if (display_cb) display_cb("OTA: Server error");
            ota_busy = false;
            return;
        }
    }
    remote.trim();

    devlog_printf("[OTA] Remote: %s, Local: %s", remote.c_str(), get_stored_version().c_str());

    if (!is_newer_version(remote)) {
        devlog_printf("[OTA] Up to date");
        if (display_cb) display_cb("OTA: Latest version (" + get_stored_version() + ")");
        ota_busy = false;
        return;
    }

    // ================= SAFE MODE (now handled by wifi_ota_task) =================
    devlog_printf("[OTA] Update available (%s). Downloading...", remote.c_str());

    if (display_cb) display_cb("OTA: Preparing...");

    // Let SDIO settle
    vTaskDelay(pdMS_TO_TICKS(2000));

    if (!wait_for_wifi_settle(10000)) {
        devlog_printf("[OTA] WiFi lost during download prep");
        if (display_cb) display_cb("OTA: WiFi lost");
        ota_busy = false;
        return;
    }

    // Download discovers size from Content-Length on its own GET — no separate HEAD needed
    bool success = ota_download_firmware(0);

    if (!success) {
        devlog_printf("[OTA] FAILED after %d retries", OTA_MAX_RETRIES);
        if (display_cb) display_cb("OTA: Update failed. Try later.");
        ota_busy = false;
        return;
    }

    // ===== SUCCESS =====
    save_version(remote);
    g_has_pending = false;
    g_pending_version = "";
    devlog_printf("[OTA] SUCCESS — version %s installed", remote.c_str());

    if (display_cb) display_cb("Update success. Rebooting...");
    if (progress_cb) progress_cb(100);

    ota_busy = false;
    vTaskDelay(pdMS_TO_TICKS(2000));
    ESP.restart();
}

// ================= AUTO-UPDATE API =================

bool ota_service_check_remote_version(void)
{
    if (ota_busy) {
        devlog_printf("[OTA-AUTO] Skip — install in progress");
        return false;
    }

    if (!net_is_online()) {
        devlog_printf("[OTA-AUTO] Skip — no network (Wi-Fi/USB)");
        return false;
    }

    /* Honor postpone window (session-only). */
    if (g_postpone_until_ms != 0 && millis() < g_postpone_until_ms) {
        devlog_printf("[OTA-AUTO] Skip — postpone active (%llums left)",
                      (unsigned long long)(g_postpone_until_ms - millis()));
        return false;
    }

    /* Lightweight version-only fetch, with retry + AES-DMA reserve release so the
       hardware-AES handshake reliably gets contiguous internal DMA RAM. */
    String remote;
    {
        int code = ota_https_get_retry(OTA_VERSION_URL, &remote);
        if (code != 200) {
            devlog_printf("[OTA-AUTO] Version fetch failed after retries: %d", code);
            return false;
        }
    }
    remote.trim();

    if (remote.length() == 0) {
        devlog_printf("[OTA-AUTO] Empty version response");
        return false;
    }

    devlog_printf("[OTA-AUTO] Remote: %s, Installed: %s",
                  remote.c_str(), get_stored_version().c_str());

    bool p4_newer = is_newer_version(remote);
    if (p4_newer && is_version_skipped(remote)) {
        devlog_printf("[OTA-AUTO] Host version %s is skipped", remote.c_str());
        p4_newer = false;
    }

    if (p4_newer) {
        g_pending_version = remote;
        g_has_pending = true;
        devlog_printf("[OTA-AUTO] PENDING host update: %s", remote.c_str());
        return true;
    }

#if ENABLE_WIFI_FW_OTA
    /* Host image current/skipped — check the C6 co-processor firmware so a
       C6-only update still triggers the install flow. */
    if (ota_service_wifi_fw_update_available()) {
        g_pending_version = "WiFi " + g_wifi_fw_pending_remote;
        g_has_pending = true;
        devlog_printf("[OTA-AUTO] PENDING C6 update: %s", g_wifi_fw_pending_remote.c_str());
        return true;
    }
#endif

    /* Nothing pending — clear any stale state from a previous boot. */
    if (g_has_pending) {
        g_has_pending = false;
        g_pending_version = "";
    }
    return false;
}

bool ota_service_has_pending_update(void)
{
    return g_has_pending;
}

String ota_service_pending_version(void)
{
    return g_pending_version;
}

void ota_service_clear_pending(void)
{
    g_has_pending = false;
    g_pending_version = "";
}

void ota_service_postpone(void)
{
    g_postpone_until_ms = (uint64_t)millis() + OTA_POSTPONE_DURATION_MS;
    g_has_pending = false;  /* dismiss popup until next auto-check */
    devlog_printf("[OTA] Postponed 24h");
}

void ota_service_skip_version(const String &ver)
{
    if (ver.length() == 0) return;
    save_skipped_version(ver);
    g_has_pending = false;
    g_pending_version = "";
    devlog_printf("[OTA] Skipped version %s", ver.c_str());
}

bool ota_service_is_skipped(const String &ver)
{
    return is_version_skipped(ver);
}

void ota_service_mark_running_valid(void)
{
    if (g_rollback_marked_valid) return;
    g_rollback_marked_valid = true;

    /* Cancels the pending rollback set by the bootloader when this image
       was first booted. Safe to call if no rollback is pending — the IDF
       API returns ESP_FAIL in that case and we ignore it. */
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        devlog_printf("[OTA] Running image marked VALID — rollback cancelled");
    } else {
        /* Most common: no rollback was pending (image already validated, or
           this is the factory image). Not an error condition. */
        devlog_printf("[OTA] mark_valid: %s (no rollback pending — OK)",
                      esp_err_to_name(err));
    }
}

#endif