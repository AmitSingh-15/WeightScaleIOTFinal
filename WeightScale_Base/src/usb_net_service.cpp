#include "config/app_config.h"

#if ENABLE_USB_NET_BACKUP

#if !defined(CONFIG_TINYUSB_ENABLED) || !CONFIG_TINYUSB_ENABLED
#error "ENABLE_USB_NET_BACKUP needs TinyUSB compiled in. This custom_sdkconfig \
build prunes the arduino_tinyusb component — register it in the IDF build first \
(see the USB-NCM notes). Until then keep ENABLE_USB_NET_BACKUP=0."
#endif

#include "usb_net_service.h"
#include "devlog.h"

#include <Arduino.h>
#include "USB.h"                 /* Arduino USB device object + USB.begin() */
#include "esp32-hal-tinyusb.h"   /* tinyusb_enable_interface / endpoint + string helpers */
#include "tusb.h"                /* TUD_CDC_NCM_DESCRIPTOR, tud_network_* */

#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#define USBNET_TAG "USBNET"

/* ============================================================
 * Endpoint sizing. The P4 USB-OTG is High-Speed, so bulk EPs are 512B.
 * (One of the on-hardware tuning points — drop to 64 if enumeration as a
 * Full-Speed device is ever forced.)
 * ============================================================ */
#if TUD_OPT_HIGH_SPEED
#define NCM_DATA_EP_SIZE   512
#else
#define NCM_DATA_EP_SIZE   64
#endif
#define NCM_NOTIF_EP_SIZE  16

/* ============================================================
 * State
 * ============================================================ */
static uint8_t      s_notif_ep   = 0;
static uint8_t      s_data_ep    = 0;
static uint8_t      s_mac_stridx = 0;
static esp_netif_t *s_netif      = nullptr;
static volatile bool s_linked    = false;

/* Single in-flight TX frame, guarded so only one is queued to TinyUSB at a
   time. s_tx_done is "available" (1) when no frame is pending. */
static SemaphoreHandle_t s_tx_done = nullptr;
static uint8_t  s_tx_frame[CFG_TUD_NET_MTU];
static uint16_t s_tx_len = 0;

/* Device-side MAC (used in the Ethernet frames the gadget emits). */
static uint8_t s_dev_mac[6] = {
    USB_NET_MAC_B0, USB_NET_MAC_B1, USB_NET_MAC_B2,
    USB_NET_MAC_B3, USB_NET_MAC_B4, USB_NET_MAC_B5
};

typedef struct {
    esp_netif_driver_base_t base;
} usb_netif_driver_t;

/* ============================================================
 * TinyUSB network glue (C linkage — TinyUSB's NCM class driver links these)
 * ============================================================ */
extern "C" {

/* Device MAC the NCM class advertises in emitted frames. */
uint8_t tud_network_mac_address[6] = {
    USB_NET_MAC_B0, USB_NET_MAC_B1, USB_NET_MAC_B2,
    USB_NET_MAC_B3, USB_NET_MAC_B4, USB_NET_MAC_B5
};

void tud_network_init_cb(void)
{
    /* Reset any half-queued TX on (re)mount. */
    if (s_tx_done) {
        xSemaphoreGive(s_tx_done);  /* ensure available */
    }
}

/* Frame received from the host → hand to the IP stack. The netstack copies
   into a pbuf and then frees our buffer via netif_free_rx (below). */
bool tud_network_recv_cb(const uint8_t *src, uint16_t size)
{
    if (s_netif && size) {
        void *buf = malloc(size);
        if (buf) {
            memcpy(buf, src, size);
            if (esp_netif_receive(s_netif, buf, size, nullptr) != ESP_OK) {
                free(buf);
            }
        }
    }
    tud_network_recv_renew();   /* ready for the next frame */
    return true;
}

/* TinyUSB asks us to fill `dst` with the frame we queued in netif_transmit. */
uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg)
{
    (void)ref; (void)arg;
    uint16_t n = s_tx_len;
    memcpy(dst, s_tx_frame, n);
    xSemaphoreGive(s_tx_done);  /* frame consumed → allow the next transmit */
    return n;
}

/* ---- Unused-class callback stubs --------------------------------------
   The precompiled libarduino_tinyusb.a was built with every device class
   enabled (HID/MSC/DFU/...), so usbd.c's driver table references their user
   callbacks. We only enumerate NCM, so these are never invoked at runtime —
   but the link still needs them resolved. Weak, benign no-ops. (enum params
   declared as uint8_t — ABI-compatible and ignored here.) */
__attribute__((weak)) uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{ (void)instance; return nullptr; }
__attribute__((weak)) uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id,
        uint8_t report_type, uint8_t *buffer, uint16_t reqlen)
{ (void)instance; (void)report_id; (void)report_type; (void)buffer; (void)reqlen; return 0; }
__attribute__((weak)) void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id,
        uint8_t report_type, uint8_t const *buffer, uint16_t bufsize)
{ (void)instance; (void)report_id; (void)report_type; (void)buffer; (void)bufsize; }

__attribute__((weak)) int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset,
        void *buffer, uint32_t bufsize)
{ (void)lun; (void)lba; (void)offset; (void)buffer; (void)bufsize; return -1; }
__attribute__((weak)) int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset,
        uint8_t *buffer, uint32_t bufsize)
{ (void)lun; (void)lba; (void)offset; (void)buffer; (void)bufsize; return -1; }
__attribute__((weak)) int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16],
        void *buffer, uint16_t bufsize)
{ (void)lun; (void)scsi_cmd; (void)buffer; (void)bufsize; return -1; }
__attribute__((weak)) bool tud_msc_test_unit_ready_cb(uint8_t lun)
{ (void)lun; return false; }
__attribute__((weak)) void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count,
        uint16_t *block_size)
{ (void)lun; if (block_count) *block_count = 0; if (block_size) *block_size = 0; }

__attribute__((weak)) void tud_dfu_runtime_reboot_to_dfu_cb(void) {}
__attribute__((weak)) uint32_t tud_dfu_get_timeout_cb(uint8_t alt, uint8_t state)
{ (void)alt; (void)state; return 0; }
__attribute__((weak)) void tud_dfu_download_cb(uint8_t alt, uint16_t block_num,
        uint8_t const *data, uint16_t length)
{ (void)alt; (void)block_num; (void)data; (void)length; }
__attribute__((weak)) void tud_dfu_manifest_cb(uint8_t alt) { (void)alt; }

} /* extern "C" */

/* ============================================================
 * esp_netif custom driver
 * ============================================================ */

/* Called by the IP stack when it has a frame to send out the USB link. */
static esp_err_t netif_transmit(void *h, void *buffer, size_t len)
{
    (void)h;
    if (!tud_ready() || len == 0 || len > sizeof(s_tx_frame)) {
        return ESP_FAIL;
    }
    /* Wait for the previous frame to be consumed by tud_network_xmit_cb. */
    if (xSemaphoreTake(s_tx_done, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    memcpy(s_tx_frame, buffer, len);
    s_tx_len = (uint16_t)len;

    int spins = 0;
    while (!tud_network_can_xmit((uint16_t)len)) {
        if (!tud_ready() || ++spins > 200) {
            xSemaphoreGive(s_tx_done);
            return ESP_FAIL;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    tud_network_xmit(s_tx_frame, s_tx_len);
    return ESP_OK;
}

static void netif_free_rx(void *h, void *buffer)
{
    (void)h;
    free(buffer);
}

static esp_err_t usb_post_attach(esp_netif_t *netif, void *args)
{
    usb_netif_driver_t *d = (usb_netif_driver_t *)args;
    d->base.netif = netif;

    esp_netif_driver_ifconfig_t ifcfg = {};
    ifcfg.handle               = d;
    ifcfg.transmit             = netif_transmit;
    ifcfg.driver_free_rx_buffer = netif_free_rx;
    return esp_netif_set_driver_config(netif, &ifcfg);
}

/* Apply the fixed static IP to the USB netif (no DHCP). Safe to call repeatedly
   and whenever the link comes up. */
static void usb_apply_static_ip(void)
{
    if (!s_netif) return;
    esp_netif_dhcpc_stop(s_netif);   /* no-op / ignored if not running */
    esp_netif_ip_info_t ip = {};
    ip.ip.addr      = esp_ip4addr_aton(USB_NET_STATIC_IP);
    ip.gw.addr      = esp_ip4addr_aton(USB_NET_GATEWAY);
    ip.netmask.addr = esp_ip4addr_aton(USB_NET_NETMASK);
    esp_netif_set_ip_info(s_netif, &ip);
}

static bool usb_netif_create(void)
{
    /* Static IP (no DHCP), low route priority so Wi-Fi always wins. */
    esp_netif_inherent_config_t base = {};
    base.flags        = (esp_netif_flags_t)(ESP_NETIF_FLAG_EVENT_IP_MODIFIED |
                                            ESP_NETIF_FLAG_GARP);
    base.get_ip_event  = IP_EVENT_ETH_GOT_IP;
    base.lost_ip_event = 0;
    base.if_key        = "USB_NCM";
    base.if_desc       = "usb";
    base.route_prio    = USB_NET_ROUTE_PRIO;

    esp_netif_config_t cfg = {};
    cfg.base   = &base;
    cfg.driver = nullptr;
    cfg.stack  = ESP_NETIF_NETSTACK_DEFAULT_ETH;

    s_netif = esp_netif_new(&cfg);
    if (!s_netif) {
        devlog_printf("[USBNET] esp_netif_new failed");
        return false;
    }

    usb_netif_driver_t *drv = (usb_netif_driver_t *)calloc(1, sizeof(usb_netif_driver_t));
    if (!drv) {
        devlog_printf("[USBNET] driver alloc failed");
        return false;
    }
    drv->base.post_attach = usb_post_attach;

    if (esp_netif_attach(s_netif, drv) != ESP_OK) {
        devlog_printf("[USBNET] esp_netif_attach failed");
        return false;
    }
    esp_netif_set_mac(s_netif, s_dev_mac);
    return true;
}

/* ============================================================
 * NCM USB interface descriptor (injected into Arduino's TinyUSB config)
 * ============================================================ */
static uint16_t ncm_descriptor_cb(uint8_t *dst, uint8_t *itf)
{
    /* Args: itfnum, desc_stridx(0=none), mac_stridx, ep_notif, ep_notif_size,
             ep_out, ep_in, ep_size, max_segment_size */
    uint8_t desc[] = {
        TUD_CDC_NCM_DESCRIPTOR(*itf, 0, s_mac_stridx,
                               (uint8_t)(0x80 | s_notif_ep), NCM_NOTIF_EP_SIZE,
                               (uint8_t)s_data_ep, (uint8_t)(0x80 | s_data_ep),
                               NCM_DATA_EP_SIZE, CFG_TUD_NET_MTU)
    };
    *itf += 2;  /* NCM uses 2 interfaces (control + data) */
    memcpy(dst, desc, sizeof(desc));
    return sizeof(desc);
}

/* ============================================================
 * Link monitor: drive esp_netif connected/disconnected from USB readiness.
 * (NCM has no explicit host-side link callback in this HAL, so we poll.)
 * ============================================================ */
static void usb_net_monitor_task(void *arg)
{
    (void)arg;
    bool last_mounted = false;
    int  ticks = 0;
    for (;;) {
        /* --- Diagnostics on COM8 via Serial (ESP_LOGx is gutted in Arduino
               src by CORE_DEBUG_LEVEL=0, so use Serial which hits UART0). --- */
        bool mounted = tud_mounted();
        if (mounted != last_mounted) {
            last_mounted = mounted;
            int sp = tud_speed_get();   /* 0=FULL(bulk<=64), 1=HIGH(bulk=512) */
            Serial.printf("\n[USBNET] USB %s | speed=%d(%s) | ready=%d | declared_bulk=%d\n",
                          mounted ? "MOUNTED" : "UNMOUNTED", sp,
                          sp == 1 ? "HIGH" : sp == 0 ? "FULL" : "?",
                          (int)tud_ready(), NCM_DATA_EP_SIZE);
        }
        if (++ticks % 20 == 0) {  /* ~5s heartbeat */
            Serial.printf("[USBNET] mounted=%d ready=%d linked=%d ip=%s\n",
                          (int)mounted, (int)tud_ready(), (int)s_linked,
                          usb_net_service_ip().c_str());
        }

        bool now = tud_ready();
        if (now && !s_linked) {
            s_linked = true;
            esp_netif_action_connected(s_netif, nullptr, 0, nullptr);
            usb_apply_static_ip();   /* fixed IP — no DHCP wait */
            Serial.printf("[USBNET] Link up - static IP %s\n", USB_NET_STATIC_IP);
        } else if (!now && s_linked) {
            s_linked = false;
            esp_netif_action_disconnected(s_netif, nullptr, 0, nullptr);
            Serial.printf("[USBNET] Link down\n");
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

/* ============================================================
 * Public API
 * ============================================================ */
void usb_net_service_init(void)
{
    if (s_netif) return;  /* already initialized */

    /* esp_netif + default event loop are idempotent; Wi-Fi may already own
       them, in which case these return "already done" and we move on. */
    esp_netif_init();
    esp_event_loop_create_default();

    s_tx_done = xSemaphoreCreateBinary();
    if (s_tx_done) xSemaphoreGive(s_tx_done);

    /* Claim endpoints: interrupt IN for notifications + a duplex EP for the
       NCM bulk data pair. Must happen before USB.begin(). */
    s_notif_ep = tinyusb_get_free_in_endpoint();
    s_data_ep  = tinyusb_get_free_duplex_endpoint();
    if (s_notif_ep == 0 || s_data_ep == 0) {
        devlog_printf("[USBNET] No free USB endpoints (notif=%u data=%u)",
                      s_notif_ep, s_data_ep);
        return;
    }

    /* NCM requires an iMACAddress string descriptor (12 upper-hex chars) — the
       MAC the host adopts for its end of the link (device MAC, last byte ^1).
       MUST be static: tinyusb_add_string_descriptor() stores the POINTER (it
       does not copy), so a stack buffer would dangle after this function
       returns and Windows would read a garbage MAC -> usbncm Code 10. */
    static char macstr[13];
    snprintf(macstr, sizeof(macstr), "%02X%02X%02X%02X%02X%02X",
             s_dev_mac[0], s_dev_mac[1], s_dev_mac[2],
             s_dev_mac[3], s_dev_mac[4], (uint8_t)(s_dev_mac[5] ^ 0x01));
    s_mac_stridx = tinyusb_add_string_descriptor(macstr);

    if (tinyusb_enable_interface(USB_INTERFACE_CUSTOM, TUD_CDC_NCM_DESC_LEN,
                                 ncm_descriptor_cb) != ESP_OK) {
        devlog_printf("[USBNET] enable_interface(NCM) failed");
        return;
    }

    if (!usb_netif_create()) {
        return;
    }
    esp_netif_action_start(s_netif, nullptr, 0, nullptr);
    usb_apply_static_ip();   /* assign the fixed IP up front */

    USB.begin();  /* bring up the OTG device stack with our NCM interface */

    xTaskCreatePinnedToCore(usb_net_monitor_task, "usbnet", 3072, nullptr, 5,
                            nullptr, 0);

    Serial.printf("\n[USBNET] Initialized: notif EP=0x%02X, data EP=0x%02X/0x%02X, bulk_size=%d, mac_stridx=%u\n",
                  0x80 | s_notif_ep, s_data_ep, 0x80 | s_data_ep, NCM_DATA_EP_SIZE, s_mac_stridx);
}

bool usb_net_service_is_up(void)
{
    if (!s_netif || !s_linked) return false;
    esp_netif_ip_info_t ip = {};
    return esp_netif_get_ip_info(s_netif, &ip) == ESP_OK && ip.ip.addr != 0;
}

String usb_net_service_ip(void)
{
    if (!usb_net_service_is_up()) return "";
    esp_netif_ip_info_t ip = {};
    if (esp_netif_get_ip_info(s_netif, &ip) != ESP_OK) return "";
    char buf[16];
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip.ip));
    return String(buf);
}

#endif /* ENABLE_USB_NET_BACKUP */
