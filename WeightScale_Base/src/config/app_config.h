#pragma once

// Screen and touch configuration for CrowPanel Advanced 10.1" ESP32-P4
#define DISPLAY_WIDTH   1024
#define DISPLAY_HEIGHT   600

// HX711 pins (original scale wiring, adapt on platform hardware if needed)
#define HX711_DOUT_PIN  48
#define HX711_SCK_PIN   47

// GT911 touch I2C bus (CrowPanel standard, adjust if platform uses different pins)
#define GT911_I2C_PORT  I2C_NUM_1
#define GT911_SDA_PIN   GPIO_NUM_45
#define GT911_SCL_PIN   GPIO_NUM_46
#define GT911_ADDR      0x14

// scale stabilize / hold configuration defaults
#define SCALE_DEFAULT_HOLD_THRESHOLD 0.12f
#define SCALE_DEFAULT_HOLD_DURATION_MS 600

// LVGL buffer config - AGGRESSIVE: 10 lines (~20KB for 1 buffer)
#define LVGL_BUFFER_LINES 10

// Feature flags - all enabled for full functionality
#define ENABLE_WIFI_SERVICE 1
#define ENABLE_OTA_UPDATES 1
#define ENABLE_CLOUD_SYNC 1

// Host-mediated ("data-mule") sync: the device exposes its pending records over
// the local USB link as plain HTTP, and the laptop's MFA service uploads them to
// the cloud. Lets the device sync with NO Wi-Fi/internet/TLS of its own.
#define ENABLE_LOCAL_SYNC_SERVER   1
#define LOCAL_SYNC_SERVER_PORT     8080
// Consider the laptop's MFA service "connected" if it made a request within
// this window (it polls every ~15s). Drives the home-screen "PC Sync" badge.
#define HOST_CONNECTED_TIMEOUT_MS  45000

// USB-NCM internet backup: when the C6/Wi-Fi link is down, the P4 presents
// itself to a laptop (over the native USB-OTG port) as a USB network adapter.
// With Windows Internet Connection Sharing the device gets internet over USB.
// Lower route priority than Wi-Fi, so Wi-Fi is always preferred when up.
//
// TinyUSB is pulled in by linking the precompiled libarduino_tinyusb.a and
// adding its include dirs + CONFIG_TINYUSB_* defines in platformio.ini (this
// custom_sdkconfig build otherwise prunes the arduino_tinyusb component).
//
// This flag only COMPILES the USB-NCM code in. Whether the stack is actually
// brought up at boot is a RUNTIME choice (NVS "usb_backup", OFF by default,
// toggled in Settings) — because the always-on USB/dwc2 stack reserves the
// DMA-capable RAM the Wi-Fi TLS/hardware-AES path needs for OTA + cloud sync.
// Enable USB backup only on units that have no Wi-Fi.
#define ENABLE_USB_NET_BACKUP      1
#define USB_NET_ROUTE_PRIO         10     // < Wi-Fi STA (100): backup-only route
// Static IP on the USB-NCM link. ICS DHCP proved unreliable (drops after each
// reflash), so the device self-assigns a fixed address on the laptop's
// 192.168.137.0/24 ICS subnet (gateway = the laptop). No DHCP needed: the
// device is always reachable at USB_NET_STATIC_IP, which also lets the MFA
// service find it instantly without ARP/scan.
#define USB_NET_STATIC_IP          "192.168.137.50"
#define USB_NET_GATEWAY            "192.168.137.1"
#define USB_NET_NETMASK            "255.255.255.0"
// Locally-administered gadget MAC (the device end of the USB link). The host
// (laptop) end gets a different MAC assigned by the NCM driver.
#define USB_NET_MAC_B0             0x02
#define USB_NET_MAC_B1             0x00
#define USB_NET_MAC_B2             0x00
#define USB_NET_MAC_B3             0x12
#define USB_NET_MAC_B4             0x34
#define USB_NET_MAC_B5             0x56
#define ENABLE_TOUCH_INPUT 1
#define ENABLE_HX711_SCALE 1
#define ENABLE_CALIBRATION 1
#define SCALE_TASK_STACK_SIZE 12288
#define SCALE_TASK_PRIORITY   2     // Bumped from 1: avoid WiFi/OTA (prio 3) starving the scale task on Core 1
#define SCALE_TASK_CORE       1

// WiFi/OTA task configuration
#define WIFI_OTA_TASK_STACK_SIZE   8192    // 8KB — TLS + OTA needs headroom
#define WIFI_OTA_TASK_PRIORITY     3       // Scale boost target; WiFi stays quiet during active reads
#define WIFI_OTA_TASK_CORE         1

// ESP32-P4 <-> ESP32-C6 ESP-Hosted SDIO wiring for CrowPanel Advanced 7/9/10.1".
//
// HARDWARE REVISION (PCB silkscreen "V1.0" vs "V1.1"):
//   v1.0 : 1-bit SDIO @10MHz. C6 data lines D0..D3 = GPIO 14,15,16,17.
//   v1.1 : 4-bit ("four-wire") SDIO @40MHz. Elecrow REVERSED the data lines:
//          D0..D3 = GPIO 17,16,15,14.  CLK(18) / CMD(19) / RESET(32) unchanged.
//
// Select the v1.1 wiring at build time with -DCROWPANEL_HW_V11=1
// (PlatformIO env "crowpanel-p4-101-v11"). Defaults to v1.0 when unset so the
// existing fleet is unaffected. The bus width / clock for each revision are set
// in platformio.ini (custom_sdkconfig) and config/esp_hosted_10_1_override.h.
#ifndef CROWPANEL_HW_V11
#define CROWPANEL_HW_V11 0
#endif

#define CROWPANEL_C6_SDIO_CLK_PIN   18
#define CROWPANEL_C6_SDIO_CMD_PIN   19
#if CROWPANEL_HW_V11
#define CROWPANEL_C6_SDIO_D0_PIN    17
#define CROWPANEL_C6_SDIO_D1_PIN    16
#define CROWPANEL_C6_SDIO_D2_PIN    15
#define CROWPANEL_C6_SDIO_D3_PIN    14
#else
#define CROWPANEL_C6_SDIO_D0_PIN    14
#define CROWPANEL_C6_SDIO_D1_PIN    15
#define CROWPANEL_C6_SDIO_D2_PIN    16
#define CROWPANEL_C6_SDIO_D3_PIN    17
#endif
#define CROWPANEL_C6_RESET_PIN      32

// OTA timing
#define OTA_CMD_COOLDOWN_MS        30000   // 30s between OTA check commands
#define OTA_WIFI_SETTLE_MS         10000   // WiFi must be connected this long before OTA
#define OTA_CHECK_INTERVAL_MS      30000   // 30s cooldown between version checks
#define OTA_CHUNK_SIZE             512     // SDIO-friendly chunk size
// Firmware download is fetched in small HTTP Range chunks (each a short TLS GET)
// so the host SDIO streaming RX buffer never needs a large contiguous DMA block
// (one sustained transfer OOM'd in sdio_rx_get_buffer). 16KB stays well under the
// ~21KB contiguous DMA seen at download time. Each chunk is staged in PSRAM.
#define OTA_RANGE_CHUNK            16384
#define OTA_CHUNK_DELAY_MS         40      // SDIO + AES DMA breathing per chunk
#define OTA_STALL_TIMEOUT_MS       15000   // 15s zero-progress = stall
#define OTA_MAX_RETRIES            3       // retry download up to 3x
#define OTA_HTTP_TIMEOUT_MS        10000   // 10s HTTP timeout

// C6 / Wi-Fi co-processor (ESP-Hosted slave) firmware OTA.
// The slave network_adapter.bin streams to the C6 over the SAME SDIO link as
// Wi-Fi traffic, so pacing matters: keep chunks small and add breathing room.
#define ENABLE_WIFI_FW_OTA         1       // 1 = also auto-update the C6 firmware
#define OTA_WIFI_FW_CHUNK_SIZE     1024    // bytes per esp_hosted_slave_ota_write()
#define OTA_WIFI_FW_CHUNK_DELAY_MS 20      // SDIO breathing per chunk during slave OTA

// OTA auto-update (background version polling + auto-install when idle)
#define OTA_AUTO_CHECK_INTERVAL_MS (5UL * 60UL * 1000UL)         // TESTING: 5 min between auto version checks (revert to 1h for production)
#define OTA_FIRST_CHECK_DELAY_MS   60000                          // First auto-check 1 min after boot
#define OTA_AUTO_INSTALL           1                              // 1 = install silently when idle+WiFi; 0 = prompt
#define OTA_MARK_VALID_UPTIME_MS   (5UL * 60UL * 1000UL)          // 5 min stable uptime → cancel rollback
#define OTA_POSTPONE_DURATION_MS   (24UL * 60UL * 60UL * 1000UL)  // 24h postpone (session-only)
#define OTA_IDLE_POPUP_POLL_MS     5000                           // Check idle-and-show-popup every 5s
#define OTA_IDLE_WEIGHT_THRESHOLD  0.1f                           // < 0.1kg on platform = idle

// WiFi scan
#define WIFI_SCAN_COOLDOWN_MS      8000    // 8s between scan starts
#define WIFI_SCAN_MAX_APS          20

// Sync timing
#define SYNC_INTERVAL_MS           5000    // 5s between sync attempts
#define SYNC_HTTPS_COOLDOWN_MS     10000   // 10s after WiFi connect before HTTPS
#define SYNC_TRANSPORT_COOLDOWN_MS 60000   // 60s cooldown after transport failure

// Weight stability
#define WEIGHT_NOISE_FLOOR_KG      0.3f    // Below this = zero (was 0.5)
#define WEIGHT_STABILITY_KG        0.2f    // Jitter tolerance for stable detection (was 0.5 — too loose)
#define WEIGHT_STABILITY_MS        800     // ms weight must be stable to auto-add (was 400 — too fast)
#define WEIGHT_SNAP_STEP_KG        0.1f    // Snap resolution: round UP to nearest 0.1 kg (100 g)

// Display stability (anti-flicker hold on the shown weight)
#define WEIGHT_DISPLAY_JUMP_KG     0.3f    // Change >= this updates the display instantly (new load / removal)
#define WEIGHT_DISPLAY_STABLE_MS   400     // A smaller step must persist this long before the display follows

// HX711 health
#define HX711_NO_DATA_TIMEOUT_MS   3000    // 3s no data = no sensor
#define HX711_WARMUP_MS            5000    // 5s warmup after init
#define HX711_STUCK_TIMEOUT_MS     5000    // 5s same raw value = stuck

// Heap monitoring
#define HEAP_CHECK_INTERVAL_MS     60000   // 60s between heap checks
#define HEAP_LOW_THRESHOLD_BYTES   20480   // 20KB low-memory warning

// Crash loop
#define CRASH_LOOP_MAX_BOOTS       10      // >10 crashes = safe mode (was 3, too aggressive)
#define CRASH_COUNTER_CLEAR_MS     20000   // Clear crash counter after 20s stable

// WiFi stability
#define WIFI_STABLE_AFTER_MS       15000   // 15s connected = STABLE
