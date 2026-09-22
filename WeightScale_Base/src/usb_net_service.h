#pragma once
#include <Arduino.h>
#include "config/app_config.h"
#include "wifi_service.h"   /* wifi_service_state(), WIFI_CONNECTED */

/**
 * @file usb_net_service.h
 * @brief USB-NCM internet backup link (laptop -> device over USB-OTG).
 *
 * The ESP32-P4 has no radio of its own; Wi-Fi rides the C6 over ESP-Hosted.
 * When that link is unavailable, this service brings up the P4's native
 * USB-OTG port as a USB network adapter (CDC-NCM). Plugged into a laptop with
 * Internet Connection Sharing enabled, the device obtains internet over USB.
 *
 * It registers a second esp_netif at a LOWER route priority than Wi-Fi, so the
 * existing networking code (HTTPClient / WiFiClientSecure / SNTP in
 * sync_service, ota_service, time_service) automatically prefers Wi-Fi when up
 * and falls back to USB when it is down — no changes to those callers.
 */

#if ENABLE_USB_NET_BACKUP

/* Bring up the USB-OTG NCM gadget and attach its esp_netif. Safe to call once
   from setup()/app_controller_init(). Does NOT block. */
void usb_net_service_init(void);

/* True once the host (laptop) has the NCM link up AND DHCP has yielded an IP. */
bool usb_net_service_is_up(void);

/* "x.x.x.x" of the USB interface, or "" when down. For the Settings screen. */
String usb_net_service_ip(void);

#else

inline void   usb_net_service_init(void) {}
inline bool   usb_net_service_is_up(void) { return false; }
inline String usb_net_service_ip(void) { return ""; }

#endif

/* True when the device can reach the cloud ITSELF (i.e. push sync / do OTA).
   That means Wi-Fi via the C6 — the USB-NCM link is a static, no-internet link
   used only for host-mediated sync (the laptop's MFA service pulls records and
   uploads them), so it does NOT count here; otherwise the device would keep
   failing TLS over USB and even enter OTA safe-mode hourly. The local sync
   server serves data regardless of this gate. */
static inline bool net_is_online(void)
{
    return wifi_service_state() == WIFI_CONNECTED;
}
