/**
 * @file opengnd_board_power.h
 * @brief Schematic-Hardened Soft-Power Latch (`RTC_GPIO7`), Early-Boot Rescue &
 *        Hands-Free USB ROM Download Mode for OpenGND SKU-01
 *
 * Solves the three hardware power/flashing traps on the OpenGND S1 hardware
 * (`SKU-01`, Sheet 2 `POWER`):
 *   1. Locks `PWR_Control` (`GPIO 7` / `RTC_GPIO7`) HIGH with `gpio_hold_en()` +
 *      `gpio_deep_sleep_hold_en()` at `ESP_SYSTEM_INIT_FN` priority `120` (prior
 *      to `app_main`), preventing `Q3`/`Q1` (`AO3401A`) power self-cutoff during
 *      `USB_SERIAL_JTAG` resets, WDT resets, or Panic reboots.
 *   2. Provides `opengnd_reboot_to_usb_download()` (`RTC_CNTL_FORCE_DOWNLOAD_BOOT`
 *      with `RTC_GPIO7` pad-hold kept HIGH) for 100% hands-free, teardown-free
 *      USB `WebSerial` / `esptool.py` flashing without pressing internal `SW1 (IO0)`.
 *   3. Provides an early-boot `KEY_Return` (`SW3` / `IO48`) physical rescue window
 *      before Wi-Fi/SPI/LVGL/Audio init:
 *        - Hold `SW3` 1.5s..4.0s at power-on -> Safe-Mode Wi-Fi AP + WebOTA
 *        - Hold `SW3` >= 4.0s at power-on    -> Hands-Free ROM USB Download Mode
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef OPENGND_BOARD_POWER_H
#define OPENGND_BOARD_POWER_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Outcome of the early-boot `SW3 (IO48)` physical rescue key check */
typedef enum {
    OPENGND_RESCUE_NONE = 0,        /**< Normal boot — proceed with full app startup */
    OPENGND_RESCUE_SAFE_WEBOTA = 1, /**< `SW3` held 1.5s..4.0s — boot minimal Safe-Mode AP + WebOTA */
} opengnd_boot_rescue_t;

/**
 * @brief Latch `PWR_Control` (`GPIO 7` / `RTC_GPIO7`) HIGH and engage RTC pad hold.
 *
 * Automatically invoked before `app_main()` via `ESP_SYSTEM_INIT_FN` (priority 120),
 * and safe to call idempotently from `app_main()` or before soft resets.
 */
void opengnd_power_latch_on(void);

/**
 * @brief Safely shut down battery/system power (`Q3` OFF -> `Q1` OFF -> `VSYS_4V2` 0V).
 *
 * Mutes speaker PA (`IO45`) & backlight (`IO8`), disarms runtime `WDT_RWDT`,
 * waits up to 8s for `RE_Press (IO14)` and `SW4 (IO18)` release (+80ms debounce),
 * disables `RTC_GPIO7` pad hold, drives `IO7 = 0`, waits 600ms for rail drop,
 * and falls back to deep sleep (`ext1` ANY_LOW wakeup on `IO14`/`IO18`) if USB
 * Type-C `VBUS_5V` keeps the chip powered.
 */
void opengnd_power_shutdown(void);

/**
 * @brief Soft-reboot while keeping `IO7 = HIGH` latch and clearing
 *        `FORCE_DOWNLOAD_BOOT` and any TinyUSB USB-OTG PHY overrides.
 */
_Noreturn void opengnd_power_soft_reboot(void);

/**
 * @brief Reboot hands-free into ESP32-S3 ROM USB Download Mode without teardown!
 *
 * Guarantees `IO7 = 1` + `gpio_hold_en(GPIO_NUM_7)` + `gpio_deep_sleep_hold_en()`,
 * arms a 120s `WDT_RWDT` `RESET_RTC` anti-drain guard (preserved across restart),
 * restores native `USB_SERIAL_JTAG` PHY, sets `RTC_CNTL_FORCE_DOWNLOAD_BOOT` in
 * `RTC_CNTL_OPTION1_REG`, and calls `esp_restart()`.
 */
_Noreturn void opengnd_reboot_to_usb_download(void);

/**
 * @brief Start the high-priority `ognd_pwr_sup` supervisor task (idempotent).
 *
 * Arms 2-stage silicon `WDT_RWDT` (`15s RESET_SYSTEM` -> `+5s RESET_RTC`), feeds
 * it every 50ms, gates physical gestures behind a 150ms key-release check, and
 * monitors hardware shutdown / soft-reboot / USB Download Mode holds & chords.
 */
void opengnd_power_start_supervisor(void);

/**
 * @brief Report calibrated battery voltage in mV for 3-strike UVLO cutoff.
 *
 * When `!charging` and `2500 <= vbat_mv <= 3250` for 3 consecutive reports,
 * automatically calls `opengnd_power_shutdown()` to prevent Li-ion over-discharge.
 */
void opengnd_power_report_vbat_mv(int vbat_mv, bool charging);

/** @brief Return true once `ognd_pwr_sup` is initialized and running. */
bool opengnd_power_is_supervisor_running(void);

/** @brief Return true if silicon `WDT_RWDT` is currently armed. */
bool opengnd_power_is_rwdt_armed(void);

/**
 * @brief Check `SW3` (`KEY_Return`, `IO48`) during the first 150ms of boot.
 *
 * Call at the very top of `app_main()` BEFORE initializing SPI, LCD, I2C, Audio,
 * or application tasks. Starts `ognd_pwr_sup` idempotently before returning on
 * both `OPENGND_RESCUE_NONE` and `OPENGND_RESCUE_SAFE_WEBOTA`:
 *   - Not pressed: returns `OPENGND_RESCUE_NONE` immediately.
 *   - Held 1.5s..3.9s then released: returns `OPENGND_RESCUE_SAFE_WEBOTA`.
 *   - Held >= 4.0s: directly invokes `opengnd_reboot_to_usb_download()` (never returns).
 */
opengnd_boot_rescue_t opengnd_early_boot_rescue_check(void);

#ifdef __cplusplus
}
#endif

#endif /* OPENGND_BOARD_POWER_H */
