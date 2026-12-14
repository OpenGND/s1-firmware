/**
 * @file opengnd_board_power.c
 * @brief Schematic-Hardened Soft-Power Latch, 2-Stage Silicon `WDT_RWDT`
 *        Supervisor, Physical Rescue Gestures, UVLO Protection, Safe Shutdown
 *        & Hands-Free ROM USB Download Mode Implementation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "opengnd_board_power.h"
#include "board_pins.h"

#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_private/rtc_clk.h"
#include "esp_private/startup_internal.h"
#include "esp_private/system_internal.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp32s3/rom/cache.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/wdt_hal.h"
#include "soc/gpio_reg.h"
#include "soc/rtc.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/syscon_reg.h"
#include "soc/system_reg.h"
#include "soc/system_struct.h"
#include "soc/timer_group_reg.h"
#include "soc/usb_serial_jtag_struct.h"
#include "soc/usb_wrap_struct.h"
#include "xt_instr_macros.h"

static const char *TAG = "ognd_power";

#define RESCUE_DETECT_WINDOW_MS         150U
#define RESCUE_POLL_STEP_MS             20U
#define RESCUE_SAFE_MODE_HOLD_MS        1500U
#define RESCUE_USB_DL_HOLD_MS           4000U

#define SUPERVISOR_TASK_STACK_BYTES     4096U
#define SUPERVISOR_TASK_STACK_DEPTH     (SUPERVISOR_TASK_STACK_BYTES / sizeof(StackType_t))
#define SUPERVISOR_POLL_MS              50U
#define SUPERVISOR_RELEASE_GATE_MS      150U
#define RWDT_STAGE0_TIMEOUT_MS          15000U
#define RWDT_STAGE1_TIMEOUT_MS          5000U
#define RWDT_USBDL_TIMEOUT_MS           120000U

#define GESTURE_POWEROFF_SW4_MS         4000U
#define GESTURE_POWEROFF_CHORD_MS       2000U
#define GESTURE_REBOOT_CHORD_MS         2500U
#define GESTURE_REBOOT_SW3_MIN_MS       3000U
#define GESTURE_USBDL_SW3_MS            7000U

#define SHUTDOWN_RELEASE_MAX_MS         8000U
#define SHUTDOWN_RELEASE_DEBOUNCE_MS    80U
#define SHUTDOWN_RAIL_DROP_WAIT_MS      600U

#define UVLO_VALID_MIN_MV               2500
#define UVLO_CUTOFF_MV                  3250
#define UVLO_RECOVERY_MV                3300
#define UVLO_STREAK_LIMIT               3U

static DRAM_ATTR StackType_t s_sup_stack[SUPERVISOR_TASK_STACK_DEPTH];
static DRAM_ATTR StaticTask_t s_sup_tcb;
static TaskHandle_t s_sup_task = NULL;
static volatile bool s_sup_running = false;
static volatile bool s_rwdt_armed = false;
static volatile bool s_shutting_down = false;
static uint8_t s_uvlo_streak = 0U;

static wdt_hal_context_t s_rwdt_ctx = RWDT_HAL_CONTEXT_DEFAULT();
static portMUX_TYPE s_sup_lock = portMUX_INITIALIZER_UNLOCKED;

static DRAM_ATTR volatile bool s_usb_dl_preserve_rwdt = false;
static DRAM_ATTR volatile uint32_t s_usb_dl_rwdt_ticks = 0U;

extern void __real_esp_restart_noos(void) __attribute__((noreturn));

/*
 * Intercept esp_restart_noos() ONLY during opengnd_reboot_to_usb_download() so
 * ESP-IDF's default 1000ms flashboot RWDT re-init does not clobber our 120s
 * WDT_STAGE_ACTION_RESET_RTC unattended battery-drain guard.
 */
void IRAM_ATTR __attribute__((noreturn)) __wrap_esp_restart_noos(void)
{
    if (!s_usb_dl_preserve_rwdt) {
        __real_esp_restart_noos();
    }

    esp_cpu_intr_disable(0xFFFFFFFFU);

#if SOC_RTC_WDT_SUPPORTED
    wdt_hal_context_t rtc_wdt_ctx = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_init(&rtc_wdt_ctx, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&rtc_wdt_ctx);
    wdt_hal_set_flashboot_en(&rtc_wdt_ctx, false);
    wdt_hal_config_stage(&rtc_wdt_ctx, WDT_STAGE0, s_usb_dl_rwdt_ticks, WDT_STAGE_ACTION_RESET_RTC);
    wdt_hal_config_stage(&rtc_wdt_ctx, WDT_STAGE1, 0U, WDT_STAGE_ACTION_OFF);
    wdt_hal_enable(&rtc_wdt_ctx);
    wdt_hal_feed(&rtc_wdt_ctx);
    wdt_hal_write_protect_enable(&rtc_wdt_ctx);
#endif

#if SOC_WDT_SUPPORTED
    wdt_hal_context_t wdt0_context = {.inst = WDT_MWDT0, .mwdt_dev = &TIMERG0};
    wdt_hal_write_protect_disable(&wdt0_context);
    wdt_hal_disable(&wdt0_context);
    wdt_hal_write_protect_enable(&wdt0_context);

    wdt_hal_context_t wdt1_context = {.inst = WDT_MWDT1, .mwdt_dev = &TIMERG1};
    wdt_hal_write_protect_disable(&wdt1_context);
    wdt_hal_disable(&wdt1_context);
    wdt_hal_write_protect_enable(&wdt1_context);
#endif

#ifdef CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    extern int _bss_end;
    if (esp_ptr_external_ram(esp_cpu_get_sp())) {
        uint32_t new_sp = ((uint32_t)&_bss_end) & ~15U;
        SET_STACK(new_sp);
    }
#endif

    const uint32_t core_id = esp_cpu_get_core_id();
#if !CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
    const uint32_t other_core_id = (core_id == 0U) ? 1U : 0U;
    esp_rom_software_reset_cpu(other_core_id);
    esp_cpu_stall(other_core_id);
#endif

    Cache_Disable_ICache();
    Cache_Disable_DCache();

    WRITE_PERI_REG(GPIO_FUNC0_IN_SEL_CFG_REG, 0x30);
    WRITE_PERI_REG(GPIO_FUNC1_IN_SEL_CFG_REG, 0x30);
    WRITE_PERI_REG(GPIO_FUNC2_IN_SEL_CFG_REG, 0x30);
    WRITE_PERI_REG(GPIO_FUNC3_IN_SEL_CFG_REG, 0x30);
    WRITE_PERI_REG(GPIO_FUNC4_IN_SEL_CFG_REG, 0x30);
    WRITE_PERI_REG(GPIO_FUNC5_IN_SEL_CFG_REG, 0x30);

    esp_system_reset_modules_on_exit();

    SET_PERI_REG_MASK(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_USB_RST);
    CLEAR_PERI_REG_MASK(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_USB_RST);

#if !CONFIG_IDF_ENV_FPGA
    rtc_clk_cpu_set_to_default_config();
#endif

#if !CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
    REG_WRITE(SYSTEM_CORE_1_CONTROL_1_REG, 0);
#endif

    if (core_id == 0U) {
#if !CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
        esp_rom_software_reset_cpu(1);
#endif
        esp_rom_software_reset_cpu(0);
    }
#if !CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
    else {
        esp_rom_software_reset_cpu(0);
        esp_cpu_unstall(0);
        esp_rom_software_reset_cpu(1);
    }
#endif

    for (;;) {}
}

/* -------------------------------------------------------------------------
 * 1. Core RTC Pad-Hold Power Latch (`PWR_Control` = GPIO7 / RTC_GPIO7)
 * ------------------------------------------------------------------------- */
void opengnd_power_latch_on(void)
{
#if (BOARD_PWR_HOLD_PIN != BOARD_PIN_NC)
    const gpio_num_t pwr_gpio = (gpio_num_t)BOARD_PWR_HOLD_PIN;
    gpio_hold_dis(pwr_gpio);
    gpio_reset_pin(pwr_gpio);
    gpio_set_direction(pwr_gpio, GPIO_MODE_INPUT_OUTPUT);
    gpio_set_level(pwr_gpio, (uint32_t)BOARD_PWR_HOLD_ACTIVE_LEVEL);
    gpio_hold_en(pwr_gpio);
    gpio_deep_sleep_hold_en();
#endif
}

/*
 * Earliest-stage system constructor (priority 120, runs BEFORE `app_main`).
 * Latches `IO7 = 1` + `gpio_hold_en` within milliseconds of 2nd-stage boot so
 * brief presses of `RE_Press (IO14)` or `SW4 (IO18)` immediately lock `Q3`/`Q1`
 * ON and survive subsequent USB_SERIAL_JTAG or watchdog resets.
 */
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
ESP_SYSTEM_INIT_FN(opengnd_power_hold_early, CORE, BIT(0), 120)
#else
ESP_SYSTEM_INIT_FN(opengnd_power_hold_early, BIT(0), 120)
#endif
{
    opengnd_power_latch_on();
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * 2. Silicon `WDT_RWDT` Helpers & High-Priority Supervisor (`ognd_pwr_sup`)
 * ------------------------------------------------------------------------- */
static uint32_t rwdt_ms_to_ticks(uint32_t timeout_ms)
{
    uint32_t slow_hz = rtc_clk_slow_freq_get_hz();
    if (slow_hz == 0U) {
        slow_hz = 136000U;
    }
    uint32_t ticks = (uint32_t)(((uint64_t)timeout_ms * (uint64_t)slow_hz) / 1000ULL);
    return (ticks < 2U) ? 2U : ticks;
}

static void rwdt_arm_runtime(void)
{
    uint32_t stg0_ticks = rwdt_ms_to_ticks(RWDT_STAGE0_TIMEOUT_MS);
    uint32_t stg1_ticks = rwdt_ms_to_ticks(RWDT_STAGE1_TIMEOUT_MS);

    portENTER_CRITICAL(&s_sup_lock);
    if (!s_shutting_down) {
        wdt_hal_init(&s_rwdt_ctx, WDT_RWDT, 0, false);
        wdt_hal_write_protect_disable(&s_rwdt_ctx);
        wdt_hal_set_flashboot_en(&s_rwdt_ctx, false);
        wdt_hal_config_stage(&s_rwdt_ctx, WDT_STAGE0, stg0_ticks, WDT_STAGE_ACTION_RESET_SYSTEM);
        wdt_hal_config_stage(&s_rwdt_ctx, WDT_STAGE1, stg1_ticks, WDT_STAGE_ACTION_RESET_RTC);
        wdt_hal_enable(&s_rwdt_ctx);
        wdt_hal_feed(&s_rwdt_ctx);
        wdt_hal_write_protect_enable(&s_rwdt_ctx);
        s_rwdt_armed = true;
    }
    portEXIT_CRITICAL(&s_sup_lock);
}

static void rwdt_feed_runtime(void)
{
    portENTER_CRITICAL(&s_sup_lock);
    if (s_rwdt_armed && !s_shutting_down) {
        wdt_hal_write_protect_disable(&s_rwdt_ctx);
        wdt_hal_feed(&s_rwdt_ctx);
        wdt_hal_write_protect_enable(&s_rwdt_ctx);
    }
    portEXIT_CRITICAL(&s_sup_lock);
}

static void rwdt_disarm(void)
{
    portENTER_CRITICAL(&s_sup_lock);
    wdt_hal_write_protect_disable(&s_rwdt_ctx);
    wdt_hal_feed(&s_rwdt_ctx);
    wdt_hal_disable(&s_rwdt_ctx);
    wdt_hal_set_flashboot_en(&s_rwdt_ctx, false);
    wdt_hal_write_protect_enable(&s_rwdt_ctx);
    s_rwdt_armed = false;
    portEXIT_CRITICAL(&s_sup_lock);
}

static void configure_key_input_non_destructive(int pin, bool clear_rtcio)
{
    if (pin == BOARD_PIN_NC) {
        return;
    }
    const gpio_num_t g = (gpio_num_t)pin;
    if (clear_rtcio && rtc_gpio_is_valid_gpio(g)) {
        rtc_gpio_deinit(g);
    }
    /* Set direction + pull-up without gpio_config() so existing app GPIO ISRs stay intact */
    gpio_set_direction(g, GPIO_MODE_INPUT);
    if (BOARD_BTN_ACTIVE_LEVEL == 0) {
        gpio_pullup_en(g);
        gpio_pulldown_dis(g);
    } else {
        gpio_pulldown_en(g);
        gpio_pullup_dis(g);
    }
}

static inline bool is_key_pressed(int pin)
{
    if (pin == BOARD_PIN_NC) {
        return false;
    }
    return gpio_get_level((gpio_num_t)pin) == BOARD_BTN_ACTIVE_LEVEL;
}

static void safe_delay_ms(uint32_t ms)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
        vTaskDelay(pdMS_TO_TICKS(ms));
    } else {
        esp_rom_delay_us(ms * 1000U);
    }
}

static void power_supervisor_task(void *arg)
{
    (void)arg;

    const bool from_deepsleep = (esp_reset_reason() == ESP_RST_DEEPSLEEP);
    configure_key_input_non_destructive(BOARD_ENC_BTN_PIN, from_deepsleep);
    configure_key_input_non_destructive(BOARD_BTN_PIN_SETTINGS, true);
    configure_key_input_non_destructive(BOARD_BTN_PIN_RETURN, from_deepsleep);

    rwdt_arm_runtime();
    s_sup_running = true;

    ESP_LOGI(TAG, "Power supervisor `ognd_pwr_sup` active (RWDT S0=%ums SYS, S1=%ums RTC)",
             (unsigned)RWDT_STAGE0_TIMEOUT_MS, (unsigned)RWDT_STAGE1_TIMEOUT_MS);

    bool gestures_armed = false;
    uint32_t release_streak_ms = 0U;
    uint32_t sw4_hold_ms = 0U;
    uint32_t chord_off_ms = 0U;
    uint32_t chord_reboot_ms = 0U;
    uint32_t sw3_solo_ms = 0U;

    for (;;) {
        rwdt_feed_runtime();

        if (s_shutting_down) {
            vTaskDelay(pdMS_TO_TICKS(SUPERVISOR_POLL_MS));
            continue;
        }

        bool k14 = is_key_pressed(BOARD_ENC_BTN_PIN);
        bool k18 = is_key_pressed(BOARD_BTN_PIN_SETTINGS);
        bool k48 = is_key_pressed(BOARD_BTN_PIN_RETURN);

        if (!gestures_armed) {
            if (!k14 && !k18 && !k48) {
                release_streak_ms += SUPERVISOR_POLL_MS;
                if (release_streak_ms >= SUPERVISOR_RELEASE_GATE_MS) {
                    gestures_armed = true;
                }
            } else {
                release_streak_ms = 0U;
            }
            vTaskDelay(pdMS_TO_TICKS(SUPERVISOR_POLL_MS));
            continue;
        }

        /* Power-off chord: SW4 (IO18) + SW3 (IO48) >= 2000ms */
        if (k18 && k48) {
            chord_off_ms += SUPERVISOR_POLL_MS;
            if (chord_off_ms >= GESTURE_POWEROFF_CHORD_MS) {
                ESP_LOGW(TAG, "Physical chord SW4+SW3 >= %ums -> shutting down battery rail!",
                         (unsigned)GESTURE_POWEROFF_CHORD_MS);
                opengnd_power_shutdown();
            }
        } else {
            chord_off_ms = 0U;
        }

        /* Power-off solo: SW4 (IO18) >= 4000ms */
        if (k18) {
            sw4_hold_ms += SUPERVISOR_POLL_MS;
            if (sw4_hold_ms >= GESTURE_POWEROFF_SW4_MS) {
                ESP_LOGW(TAG, "Physical SW4 >= %ums -> shutting down battery rail!",
                         (unsigned)GESTURE_POWEROFF_SW4_MS);
                opengnd_power_shutdown();
            }
        } else {
            sw4_hold_ms = 0U;
        }

        /* Force soft-reboot chord: SW3 (IO48) + IO14 >= 2500ms (immediate) */
        if (k48 && k14 && !k18) {
            chord_reboot_ms += SUPERVISOR_POLL_MS;
            if (chord_reboot_ms >= GESTURE_REBOOT_CHORD_MS) {
                ESP_LOGW(TAG, "Physical chord SW3+IO14 >= %ums -> force soft reboot!",
                         (unsigned)GESTURE_REBOOT_CHORD_MS);
                opengnd_power_soft_reboot();
            }
        } else {
            chord_reboot_ms = 0U;
        }

        /* Solo SW3 (IO48): >= 7000ms -> USB DL; 3000..6999ms on release -> soft reboot */
        if (k48 && !k18 && !k14) {
            sw3_solo_ms += SUPERVISOR_POLL_MS;
            if (sw3_solo_ms >= GESTURE_USBDL_SW3_MS) {
                ESP_LOGW(TAG, "Physical SW3 >= %ums -> entering hands-free USB Download Mode!",
                         (unsigned)GESTURE_USBDL_SW3_MS);
                opengnd_reboot_to_usb_download();
            }
        } else {
            if (!k48 && !k18 && !k14 &&
                sw3_solo_ms >= GESTURE_REBOOT_SW3_MIN_MS &&
                sw3_solo_ms < GESTURE_USBDL_SW3_MS) {
                ESP_LOGW(TAG, "Physical SW3 released after %ums -> force soft reboot!",
                         (unsigned)sw3_solo_ms);
                opengnd_power_soft_reboot();
            }
            sw3_solo_ms = 0U;
        }

        vTaskDelay(pdMS_TO_TICKS(SUPERVISOR_POLL_MS));
    }
}

void opengnd_power_start_supervisor(void)
{
    if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) {
        return;
    }

    bool need_create = false;
    portENTER_CRITICAL(&s_sup_lock);
    if (s_sup_task == NULL && !s_shutting_down) {
        need_create = true;
    }
    portEXIT_CRITICAL(&s_sup_lock);

    if (!need_create) {
        return;
    }

    TaskHandle_t created = xTaskCreateStaticPinnedToCore(
        power_supervisor_task,
        "ognd_pwr_sup",
        SUPERVISOR_TASK_STACK_DEPTH,
        NULL,
        (UBaseType_t)(configMAX_PRIORITIES - 1),
        s_sup_stack,
        &s_sup_tcb,
        tskNO_AFFINITY);

    portENTER_CRITICAL(&s_sup_lock);
    if (s_sup_task == NULL) {
        s_sup_task = created;
    }
    portEXIT_CRITICAL(&s_sup_lock);
}

bool opengnd_power_is_supervisor_running(void)
{
    return s_sup_running && (s_sup_task != NULL);
}

bool opengnd_power_is_rwdt_armed(void)
{
    bool armed = false;
    portENTER_CRITICAL(&s_sup_lock);
    armed = s_rwdt_armed && (s_rwdt_ctx.rwdt_dev != NULL) && wdt_hal_is_enabled(&s_rwdt_ctx);
    portEXIT_CRITICAL(&s_sup_lock);
    return armed;
}

/* -------------------------------------------------------------------------
 * 3. Low-Battery UVLO Cutoff Protection
 * ------------------------------------------------------------------------- */
void opengnd_power_report_vbat_mv(int vbat_mv, bool charging)
{
    bool trigger_shutdown = false;

    portENTER_CRITICAL(&s_sup_lock);
    if (charging || vbat_mv > UVLO_RECOVERY_MV) {
        s_uvlo_streak = 0U;
    } else if (!s_shutting_down && vbat_mv >= UVLO_VALID_MIN_MV && vbat_mv <= UVLO_CUTOFF_MV) {
        if (s_uvlo_streak < UINT8_MAX) {
            s_uvlo_streak++;
        }
        if (s_uvlo_streak >= UVLO_STREAK_LIMIT) {
            trigger_shutdown = true;
        }
    }
    portEXIT_CRITICAL(&s_sup_lock);

    if (trigger_shutdown) {
        ESP_LOGW(TAG, "Low-battery UVLO triggered (%d mV <= %d mV x%u, not charging) -> cutting battery rail!",
                 vbat_mv, UVLO_CUTOFF_MV, (unsigned)UVLO_STREAK_LIMIT);
        opengnd_power_shutdown();
    }
}

/* -------------------------------------------------------------------------
 * 4. Safe Software Power-Off (`Q3` OFF -> `Q1` OFF -> `VSYS_4V2` Cut)
 * ------------------------------------------------------------------------- */
void opengnd_power_shutdown(void)
{
    bool already_stopping = false;
    portENTER_CRITICAL(&s_sup_lock);
    if (s_shutting_down) {
        already_stopping = true;
    } else {
        s_shutting_down = true;
    }
    portEXIT_CRITICAL(&s_sup_lock);

    if (already_stopping) {
        for (;;) {
            safe_delay_ms(1000U);
        }
    }

    ESP_LOGW(TAG, "Preparing safe battery power-off: muting PA/backlight, disarming RWDT & waiting key release...");

    /* Mute Class-D PA (`IO45`) and turn off LCD Backlight (`IO8`) immediately */
    if (BOARD_PA_ENABLE_PIN != BOARD_PIN_NC) {
        gpio_set_direction((gpio_num_t)BOARD_PA_ENABLE_PIN, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)BOARD_PA_ENABLE_PIN, (uint32_t)(!BOARD_PA_ENABLE_ACTIVE_LEVEL));
    }
    if (BOARD_LCD_PIN_BL != BOARD_PIN_NC) {
        gpio_set_direction((gpio_num_t)BOARD_LCD_PIN_BL, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)BOARD_LCD_PIN_BL, (uint32_t)(!BOARD_LCD_BL_ACTIVE_LEVEL));
    }

    rwdt_disarm();

    /* Ensure power-on keys (`IO14`, `IO18`) read reliably and wait up to 8s for release */
    configure_key_input_non_destructive(BOARD_ENC_BTN_PIN, false);
    configure_key_input_non_destructive(BOARD_BTN_PIN_SETTINGS, false);

    uint32_t waited_ms = 0U;
    uint32_t release_debounce_ms = 0U;
    while (waited_ms < SHUTDOWN_RELEASE_MAX_MS) {
        bool enc_pressed = is_key_pressed(BOARD_ENC_BTN_PIN);
        bool set_pressed = is_key_pressed(BOARD_BTN_PIN_SETTINGS);
        if (!enc_pressed && !set_pressed) {
            release_debounce_ms += 20U;
            if (release_debounce_ms >= SHUTDOWN_RELEASE_DEBOUNCE_MS) {
                break;
            }
        } else {
            release_debounce_ms = 0U;
        }
        safe_delay_ms(20U);
        waited_ms += 20U;
    }

#if (BOARD_PWR_HOLD_PIN != BOARD_PIN_NC)
    const gpio_num_t pwr_gpio = (gpio_num_t)BOARD_PWR_HOLD_PIN;
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis(pwr_gpio);
    gpio_reset_pin(pwr_gpio);
    gpio_set_direction(pwr_gpio, GPIO_MODE_OUTPUT);
    gpio_set_level(pwr_gpio, (uint32_t)(!BOARD_PWR_HOLD_ACTIVE_LEVEL));
#endif

    /* Wait 600ms for R14 (100k) / R3 (30k) to collapse Q3 & Q1 on battery power */
    safe_delay_ms(SHUTDOWN_RAIL_DROP_WAIT_MS);

    /* Fallback when USB Type-C VBUS_5V or bench VDD_3V3 keeps the rail alive */
    uint64_t ext1_mask = 0ULL;
    if (BOARD_ENC_BTN_PIN != BOARD_PIN_NC && esp_sleep_is_valid_wakeup_gpio((gpio_num_t)BOARD_ENC_BTN_PIN)) {
        ext1_mask |= (1ULL << BOARD_ENC_BTN_PIN);
        gpio_pullup_en((gpio_num_t)BOARD_ENC_BTN_PIN);
        gpio_pulldown_dis((gpio_num_t)BOARD_ENC_BTN_PIN);
    }
    if (BOARD_BTN_PIN_SETTINGS != BOARD_PIN_NC && esp_sleep_is_valid_wakeup_gpio((gpio_num_t)BOARD_BTN_PIN_SETTINGS)) {
        ext1_mask |= (1ULL << BOARD_BTN_PIN_SETTINGS);
        gpio_pullup_en((gpio_num_t)BOARD_BTN_PIN_SETTINGS);
        gpio_pulldown_dis((gpio_num_t)BOARD_BTN_PIN_SETTINGS);
    }
    (void)esp_sleep_disable_ext1_wakeup_io(0ULL);
    if (ext1_mask != 0ULL) {
        esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
        esp_sleep_enable_ext1_wakeup_io(ext1_mask, ESP_EXT1_WAKEUP_ANY_LOW);
    }

    esp_deep_sleep_start();
}

/* -------------------------------------------------------------------------
 * 5. Soft Reboot (Clears FORCE_DOWNLOAD_BOOT & TinyUSB PHY Overrides)
 * ------------------------------------------------------------------------- */
static void restore_native_usj_phy_with_se0_detach(void)
{
    /* Ensure both USB Wrap (OTG) and USB-Serial-JTAG bus clocks are enabled */
    SYSTEM.perip_clk_en0.usb_clk_en = 1;
    SYSTEM.perip_rst_en0.usb_rst = 0;
    SYSTEM.perip_clk_en1.usb_device_clk_en = 1;
    SYSTEM.perip_rst_en1.usb_device_rst = 0;

    /* Pull D+ & D- LOW (SE0) on both controllers before switching PHY mux */
    USB_WRAP.otg_conf.dp_pullup = 0;
    USB_WRAP.otg_conf.dm_pullup = 0;
    USB_WRAP.otg_conf.dp_pulldown = 1;
    USB_WRAP.otg_conf.dm_pulldown = 1;
    USB_WRAP.otg_conf.pad_pull_override = 1;

    USB_SERIAL_JTAG.conf0.phy_sel = 0;
    USB_SERIAL_JTAG.conf0.dp_pullup = 0;
    USB_SERIAL_JTAG.conf0.dm_pullup = 0;
    USB_SERIAL_JTAG.conf0.dp_pulldown = 1;
    USB_SERIAL_JTAG.conf0.dm_pulldown = 1;
    USB_SERIAL_JTAG.conf0.pad_pull_override = 1;
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 1;

    /* Route internal FSLS PHY back to USB_SERIAL_JTAG while holding SE0 */
    REG_CLR_BIT(RTC_CNTL_USB_CONF_REG,
                RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL | RTC_CNTL_USB_RESET_DISABLE);

    /* Hold SE0 for 60 ms so macOS/Windows/Linux XHCI tears down TinyUSB device */
    esp_rom_delay_us(60000);

    /* Reset USB OTG/Wrap peripheral and release USJ pull override (dp_pullup=1) */
    SYSTEM.perip_rst_en0.usb_rst = 1;
    SYSTEM.perip_rst_en0.usb_rst = 0;

    USB_SERIAL_JTAG.conf0.dp_pulldown = 0;
    USB_SERIAL_JTAG.conf0.dm_pulldown = 0;
    USB_SERIAL_JTAG.conf0.dp_pullup = 1;
    USB_SERIAL_JTAG.conf0.pad_pull_override = 0;
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 1;
}

_Noreturn void opengnd_power_soft_reboot(void)
{
    ESP_LOGW(TAG, "Soft rebooting with IO7=HIGH latch and native USB PHY restoration...");
    opengnd_power_latch_on();

    s_usb_dl_preserve_rwdt = false;
    rwdt_disarm();

    REG_CLR_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    restore_native_usj_phy_with_se0_detach();

    esp_rom_delay_us(20000);
    esp_restart();
    for (;;) {}
}

/* -------------------------------------------------------------------------
 * 6. Hands-Free / Teardown-Free Reboot into ROM USB Download Mode
 * ------------------------------------------------------------------------- */
_Noreturn void opengnd_reboot_to_usb_download(void)
{
    ESP_LOGW(TAG, "Locking IO7=HIGH, arming 120s RWDT RESET_RTC guard & entering ROM USB Download Mode!");
    opengnd_power_latch_on();

    uint32_t dl_ticks = rwdt_ms_to_ticks(RWDT_USBDL_TIMEOUT_MS);
    portENTER_CRITICAL(&s_sup_lock);
    s_usb_dl_rwdt_ticks = dl_ticks;
    s_usb_dl_preserve_rwdt = true;
    wdt_hal_init(&s_rwdt_ctx, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&s_rwdt_ctx);
    wdt_hal_set_flashboot_en(&s_rwdt_ctx, false);
    wdt_hal_config_stage(&s_rwdt_ctx, WDT_STAGE0, dl_ticks, WDT_STAGE_ACTION_RESET_RTC);
    wdt_hal_config_stage(&s_rwdt_ctx, WDT_STAGE1, 0U, WDT_STAGE_ACTION_OFF);
    wdt_hal_enable(&s_rwdt_ctx);
    wdt_hal_feed(&s_rwdt_ctx);
    wdt_hal_write_protect_enable(&s_rwdt_ctx);
    s_rwdt_armed = true;
    portEXIT_CRITICAL(&s_sup_lock);

    /* Restore internal USB PHY mux from TinyUSB USB-OTG back to USB_SERIAL_JTAG (0x303A:0x1001) */
    restore_native_usj_phy_with_se0_detach();

    /* Force 1st-stage ROM bootloader into USB Download Mode without opening enclosure */
    REG_SET_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);

    esp_rom_delay_us(20000);
    esp_restart();
    for (;;) {}
}

/* -------------------------------------------------------------------------
 * 7. Early-Boot Physical Key Emergency Rescue (`SW3 KEY_Return` = IO48)
 * ------------------------------------------------------------------------- */
opengnd_boot_rescue_t opengnd_early_boot_rescue_check(void)
{
    opengnd_power_latch_on();

    if (BOARD_BTN_PIN_RETURN == BOARD_PIN_NC) {
        opengnd_power_start_supervisor();
        return OPENGND_RESCUE_NONE;
    }

    const gpio_num_t ret_gpio = (gpio_num_t)BOARD_BTN_PIN_RETURN;
    gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << ret_gpio),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = (BOARD_BTN_ACTIVE_LEVEL == 0) ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = (BOARD_BTN_ACTIVE_LEVEL != 0) ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_cfg);
    esp_rom_delay_us(2000);

    bool detected_press = false;
    for (uint32_t ms = 0; ms < RESCUE_DETECT_WINDOW_MS; ms += 15U) {
        if (gpio_get_level(ret_gpio) == BOARD_BTN_ACTIVE_LEVEL) {
            detected_press = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }

    if (!detected_press) {
        opengnd_power_start_supervisor();
        return OPENGND_RESCUE_NONE;
    }

    ESP_LOGW(TAG, "Early-Boot Rescue Key (`SW3` IO%d) detected! Hold >=1.5s & release for Safe-Mode WebOTA, or hold >=4.0s for USB Download Mode...",
             BOARD_BTN_PIN_RETURN);

    uint32_t held_ms = 0;
    while (gpio_get_level(ret_gpio) == BOARD_BTN_ACTIVE_LEVEL) {
        vTaskDelay(pdMS_TO_TICKS(RESCUE_POLL_STEP_MS));
        held_ms += RESCUE_POLL_STEP_MS;

        if ((held_ms % 500U) == 0U) {
            ESP_LOGW(TAG, "  `SW3` rescue hold: %u ms...", (unsigned)held_ms);
        }

        if (held_ms >= RESCUE_USB_DL_HOLD_MS) {
            ESP_LOGW(TAG, "`SW3` held >= %u ms -> Entering Hands-Free ROM USB Download Mode!",
                     (unsigned)RESCUE_USB_DL_HOLD_MS);
            opengnd_reboot_to_usb_download();
        }
    }

    if (held_ms >= RESCUE_SAFE_MODE_HOLD_MS) {
        ESP_LOGW(TAG, "`SW3` held %u ms -> Entering Minimal Safe-Mode Wi-Fi AP + WebOTA Rescue!",
                 (unsigned)held_ms);
        opengnd_power_start_supervisor();
        return OPENGND_RESCUE_SAFE_WEBOTA;
    }

    ESP_LOGI(TAG, "`SW3` released at %u ms (< 1500 ms); continuing normal boot.", (unsigned)held_ms);
    opengnd_power_start_supervisor();
    return OPENGND_RESCUE_NONE;
}
