#pragma once

/*
 * CrowPanel Advanced 10.1" ESP32-P4 + ESP32-C6 ESP-Hosted override.
 *
 * Arduino's stock esp32p4 variant is built for a generic 4-bit, 40 MHz SDIO
 * C6 link with reset on GPIO54. Elecrow's panels need different settings, and
 * those settings DIFFER BETWEEN PCB REVISIONS:
 *
 *   v1.0 : 1-bit SDIO, 10 MHz, reset GPIO32. Data D0..D3 = 14,15,16,17.
 *   v1.1 : 4-bit SDIO, 40 MHz, reset GPIO32. Data D0..D3 = 17,16,15,14
 *          (the four data lines were reversed — "four-wire" Wi-Fi upgrade).
 *
 * Selected via -DCROWPANEL_HW_V11=1 (PlatformIO env crowpanel-p4-101-v11).
 * Keeping the wrong revision's settings makes the C6 transport fail to come
 * up at all, which on the new boards shows as "Wi-Fi dead + constant reboot".
 *
 * This header is force-included into every TU (see build_opt.h). The
 * authoritative values for the IDF component build come from platformio.ini
 * custom_sdkconfig; this header keeps any direct sdkconfig.h consumers in sync.
 */
#include <sdkconfig.h>

/* Default to v1.0 when the build flag is absent (existing fleet). */
#ifndef CROWPANEL_HW_V11
#define CROWPANEL_HW_V11 0
#endif

#ifdef CONFIG_SOC_SDMMC_IO_POWER_EXTERNAL
#undef CONFIG_SOC_SDMMC_IO_POWER_EXTERNAL
#endif

/* Common: C6 reset line is GPIO32 on every CrowPanel 7/9/10.1 revision. */
#ifdef CONFIG_ESP_HOSTED_SDIO_GPIO_RESET_SLAVE
#undef CONFIG_ESP_HOSTED_SDIO_GPIO_RESET_SLAVE
#endif
#define CONFIG_ESP_HOSTED_SDIO_GPIO_RESET_SLAVE 32

#ifdef CONFIG_ESP_HOSTED_GPIO_SLAVE_RESET_SLAVE
#undef CONFIG_ESP_HOSTED_GPIO_SLAVE_RESET_SLAVE
#endif
#define CONFIG_ESP_HOSTED_GPIO_SLAVE_RESET_SLAVE 32

#ifdef CONFIG_ESP_SDIO_GPIO_RESET_SLAVE
#undef CONFIG_ESP_SDIO_GPIO_RESET_SLAVE
#endif
#define CONFIG_ESP_SDIO_GPIO_RESET_SLAVE 32

#ifdef CONFIG_ESP_GPIO_SLAVE_RESET_SLAVE
#undef CONFIG_ESP_GPIO_SLAVE_RESET_SLAVE
#endif
#define CONFIG_ESP_GPIO_SLAVE_RESET_SLAVE 32

#if CROWPANEL_HW_V11
/* ================= PCB v1.1 — 4-bit SDIO, 40 MHz ================= */

#ifdef CONFIG_ESP_HOSTED_SDIO_1_BIT_BUS
#undef CONFIG_ESP_HOSTED_SDIO_1_BIT_BUS
#endif
#ifndef CONFIG_ESP_HOSTED_SDIO_4_BIT_BUS
#define CONFIG_ESP_HOSTED_SDIO_4_BIT_BUS 1
#endif

#ifdef CONFIG_ESP_HOSTED_SDIO_BUS_WIDTH
#undef CONFIG_ESP_HOSTED_SDIO_BUS_WIDTH
#endif
#define CONFIG_ESP_HOSTED_SDIO_BUS_WIDTH 4

#ifdef CONFIG_ESP_HOSTED_SDIO_CLOCK_FREQ_KHZ
#undef CONFIG_ESP_HOSTED_SDIO_CLOCK_FREQ_KHZ
#endif
#define CONFIG_ESP_HOSTED_SDIO_CLOCK_FREQ_KHZ 40000

/* 4-bit data lines (reversed vs v1.0): D0=17 D1=16 D2=15 D3=14 */
#ifndef CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D1_4BIT_BUS_SLOT_1
#define CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D1_4BIT_BUS_SLOT_1 16
#endif
#ifndef CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D2_4BIT_BUS_SLOT_1
#define CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D2_4BIT_BUS_SLOT_1 15
#endif
#ifndef CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D3_4BIT_BUS_SLOT_1
#define CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D3_4BIT_BUS_SLOT_1 14
#endif

#ifdef CONFIG_ESP_SDIO_1_BIT_BUS
#undef CONFIG_ESP_SDIO_1_BIT_BUS
#endif
#ifndef CONFIG_ESP_SDIO_4_BIT_BUS
#define CONFIG_ESP_SDIO_4_BIT_BUS 1
#endif

#ifdef CONFIG_ESP_SDIO_BUS_WIDTH
#undef CONFIG_ESP_SDIO_BUS_WIDTH
#endif
#define CONFIG_ESP_SDIO_BUS_WIDTH 4

#ifdef CONFIG_ESP_SDIO_CLOCK_FREQ_KHZ
#undef CONFIG_ESP_SDIO_CLOCK_FREQ_KHZ
#endif
#define CONFIG_ESP_SDIO_CLOCK_FREQ_KHZ 40000

#else
/* ================= PCB v1.0 — 1-bit SDIO, 10 MHz ================= */

#ifdef CONFIG_ESP_HOSTED_SDIO_4_BIT_BUS
#undef CONFIG_ESP_HOSTED_SDIO_4_BIT_BUS
#endif
#ifndef CONFIG_ESP_HOSTED_SDIO_1_BIT_BUS
#define CONFIG_ESP_HOSTED_SDIO_1_BIT_BUS 1
#endif

#ifdef CONFIG_ESP_HOSTED_SDIO_BUS_WIDTH
#undef CONFIG_ESP_HOSTED_SDIO_BUS_WIDTH
#endif
#define CONFIG_ESP_HOSTED_SDIO_BUS_WIDTH 1

#ifdef CONFIG_ESP_HOSTED_SDIO_CLOCK_FREQ_KHZ
#undef CONFIG_ESP_HOSTED_SDIO_CLOCK_FREQ_KHZ
#endif
#define CONFIG_ESP_HOSTED_SDIO_CLOCK_FREQ_KHZ 10000

#ifdef CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D1_4BIT_BUS_SLOT_1
#undef CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D1_4BIT_BUS_SLOT_1
#endif
#ifndef CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D1_1BIT_BUS_SLOT_1
#define CONFIG_ESP_HOSTED_PRIV_SDIO_PIN_D1_1BIT_BUS_SLOT_1 15
#endif

#ifdef CONFIG_ESP_SDIO_4_BIT_BUS
#undef CONFIG_ESP_SDIO_4_BIT_BUS
#endif
#ifndef CONFIG_ESP_SDIO_1_BIT_BUS
#define CONFIG_ESP_SDIO_1_BIT_BUS 1
#endif

#ifdef CONFIG_ESP_SDIO_BUS_WIDTH
#undef CONFIG_ESP_SDIO_BUS_WIDTH
#endif
#define CONFIG_ESP_SDIO_BUS_WIDTH 1

#ifdef CONFIG_ESP_SDIO_CLOCK_FREQ_KHZ
#undef CONFIG_ESP_SDIO_CLOCK_FREQ_KHZ
#endif
#define CONFIG_ESP_SDIO_CLOCK_FREQ_KHZ 10000

#endif  /* CROWPANEL_HW_V11 */
