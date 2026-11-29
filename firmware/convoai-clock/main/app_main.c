/**
 * @file app_main.c
 * @brief OpenGND SKU-01 · Cloud WebSocket Voice Clock Firmware
 *
 * Implements:
 *   1. `AGENTS.md §6` Anti-Lockout Soft-Power Latch (`IO7`), `ognd_pwr_sup` 2-stage
 *      `RWDT`, physical power-off/reboot/USB-download chords, 3.25V UVLO, and `SW4`
 *      local volume, brightness, and power settings.
 *   2. Dark-Locked 320x240 `NV3031A` UI (`40MHz` SPI3) with 4bpp `opengnd_utf8_font`
 *      (EN / zh-CN / zh-TW / JA / KO), 6 local and cloud roles, animated 80x80 mascots,
 *      dual live MIC/SPK VU waveforms, intercom push card, and pairing guide.
 *   3. Full-duplex 16kHz `ES7210` + `ES8311` + `I2S_NUM_1` audio pipeline driving
 *      ticketed cloud WebSocket and persistent
 *      `/api/xiaozhi/ws` background `config_sync` & `clock_intercom` listener.
 *   4. Port-80 `opengnd_webota` + `/api/v1/device/config`, `/api/v1/device/audio-test`,
 *      `/api/v1/convoai/state` & USB-JTAG HIL automation callbacks.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "board_pins.h"
#include "convoai_audio.h"
#include "convoai_avatars.h"
#include "convoai_cloud.h"
#include "convoai_config.h"
#include "convoai_http.h"
#include "convoai_local_lan.h"
#include "convoai_local_talk.h"
#include "convoai_touch.h"
#include "convoai_tasks.h"
#include "convoai_storage.h"
#include "opengnd_board_power.h"
#include "opengnd_fw_switcher.h"
#include "opengnd_i18n.h"
#include "opengnd_lcd_hil.h"
#include "opengnd_skin_runtime.h"
#include "opengnd_utf8_font.h"
#include "opengnd_webota.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/usb_serial_jtag.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "convoai_app";

#define WIFI_OK_BIT         BIT0
#define WIFI_ERR_BIT        BIT1
#define LIGHT_DARK_ENTER    2600
#define LIGHT_DARK_EXIT     2000

static EventGroupHandle_t s_wifi_ev = NULL;
static int s_wifi_retries = 0;
static bool s_sntp_started = false;
static char s_active_ssid[64] = {0};
static char s_active_ip[40] = "192.168.4.1";
static bool s_is_ap = true;

static adc_oneshot_unit_handle_t s_adc1_handle = NULL;
static adc_cali_handle_t s_adc_cali = NULL;
static bool s_bl_pwm_ready = false;
static uint8_t s_last_bl_eff = 255U;

static int s_vbat_mv = -1;
static uint8_t s_bat_pct = 0U;
static bool s_charging = false;

static volatile bool s_ui_dirty = true;
static bool s_vol_nvs_dirty = false;
static bool s_display_nvs_dirty = false;
static int64_t s_settings_changed_us = 0;

typedef enum {
    SETTINGS_VOLUME = 0,
    SETTINGS_BRIGHTNESS,
    SETTINGS_AUTO_BRIGHTNESS,
    SETTINGS_RECORDER,
    SETTINGS_POWER,
    SETTINGS_COUNT,
} settings_row_t;

static bool s_settings_open = false;
static settings_row_t s_settings_row = SETTINGS_VOLUME;
static bool s_settings_editing = false;
static bool s_settings_confirm = false;
static bool s_settings_power_selected = false;
static uint8_t s_anim_phase = 0U;
static int64_t s_pet_happy_until_us = 0;

/* Touch hit tracking */
typedef enum {
    CTZ_NONE = 0,
    CTZ_MUTE_ICON,
    CTZ_SETTINGS_ICON,
    CTZ_MASCOT_STAGE,
    CTZ_BTN_LEFT,
    CTZ_BTN_RIGHT,
    CTZ_BTN_FULL,
    CTZ_TALK,
    CTZ_TASK_LIST,
    CTZ_LOCAL_CANCEL,
    CTZ_DISMISS,
    CTZ_SETTINGS_BACK,
    CTZ_SETTINGS_VOL_MINUS,
    CTZ_SETTINGS_VOL_PLUS,
    CTZ_SETTINGS_BRIGHT_MINUS,
    CTZ_SETTINGS_BRIGHT_PLUS,
    CTZ_SETTINGS_AUTO,
    CTZ_SETTINGS_RECORDER,
    CTZ_SETTINGS_POWER,
    CTZ_SETTINGS_CANCEL,
    CTZ_SETTINGS_CONFIRM_POWER,
} touch_zone_t;

enum {
    CLOCK_TOP_BUTTON_Y = 3,
    CLOCK_TOP_BUTTON_W = 44,
    CLOCK_TOP_BUTTON_H = 31,
    CLOCK_MUTE_X = 224,
    CLOCK_SETTINGS_X = 272,
    CLOCK_HEADER_BOTTOM = 36,
    CLOCK_CONTENT_Y = 39,
    HOME_RIGHT_MARGIN = 8,
    HOME_CARD_GAP = 6,
    HOME_TASK_X = 108,
    HOME_TASK_Y = 114,
    HOME_TASK_W = OGND_LCD_W - HOME_TASK_X - HOME_RIGHT_MARGIN,
    HOME_TASK_H = OGND_LCD_H - HOME_TASK_Y - HOME_RIGHT_MARGIN,
    HOME_CLOCK_H = HOME_TASK_Y - HOME_CARD_GAP - CLOCK_CONTENT_Y,
    CLOCK_ACTION_Y = 184,
    CLOCK_ACTION_H = 48,
    CLOCK_TALK_X = 124,
    CLOCK_TALK_W = 72,
    CLOCK_HOME_TALK_X = 19,
    CLOCK_AUX_X = 208,
    CLOCK_AUX_W = 104,
};

static touch_zone_t s_pressed_zone = CTZ_NONE;
static convoai_ui_state_t s_pressed_ui_state;
static bool s_touch_was_down = false;
static uint8_t s_release_streak = 0U;

static void mark_ui_dirty(void)
{
    s_ui_dirty = true;
}

/* -------------------------------------------------------------------------
 * Backlight LEDC PWM & ADC Calibration
 * ------------------------------------------------------------------------- */
static void init_backlight_pwm(void)
{
    if (BOARD_LCD_PIN_BL == BOARD_PIN_NC) return;
    ledc_timer_config_t tcfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = BOARD_LCD_BL_PWM_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    if (ledc_timer_config(&tcfg) != ESP_OK) return;

    uint32_t init_duty = (BOARD_LCD_BL_ACTIVE_LEVEL != 0) ? 870U : (1023U - 870U);
    ledc_channel_config_t ccfg = {
        .gpio_num = BOARD_LCD_PIN_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = init_duty,
        .hpoint = 0,
    };
    if (ledc_channel_config(&ccfg) == ESP_OK) {
        s_bl_pwm_ready = true;
    }
}

static void apply_backlight_brightness(uint8_t pct)
{
    if (!s_bl_pwm_ready) return;
    if (pct < 10U) pct = 10U;
    if (pct > 100U) pct = 100U;
    if (pct == s_last_bl_eff) return;
    s_last_bl_eff = pct;
    uint32_t duty = ((uint32_t)pct * 1023U) / 100U;
    if (BOARD_LCD_BL_ACTIVE_LEVEL == 0) duty = 1023U - duty;
    (void)ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    (void)ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void init_controls_and_adc(void)
{
    uint64_t mask = 0;
    if (BOARD_ENC_BTN_PIN      != BOARD_PIN_NC) mask |= (1ULL << BOARD_ENC_BTN_PIN);
    if (BOARD_BTN_PIN_RETURN   != BOARD_PIN_NC) mask |= (1ULL << BOARD_BTN_PIN_RETURN);
    if (BOARD_BTN_PIN_SETTINGS != BOARD_PIN_NC) mask |= (1ULL << BOARD_BTN_PIN_SETTINGS);
    if (BOARD_ENC_PIN_A        != BOARD_PIN_NC) mask |= (1ULL << BOARD_ENC_PIN_A);
    if (BOARD_ENC_PIN_B        != BOARD_PIN_NC) mask |= (1ULL << BOARD_ENC_PIN_B);
    if (mask != 0) {
        gpio_config_t io = {
            .pin_bit_mask = mask,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&io);
    }

    adc_oneshot_unit_init_cfg_t ucfg = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = 0,
    };
    if (adc_oneshot_new_unit(&ucfg, &s_adc1_handle) == ESP_OK) {
        adc_oneshot_chan_cfg_t ccfg = {
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        adc_oneshot_config_channel(s_adc1_handle, (adc_channel_t)BOARD_LIGHT_ADC_CHANNEL, &ccfg);
        adc_oneshot_config_channel(s_adc1_handle, (adc_channel_t)BOARD_BAT_ADC_CHANNEL, &ccfg);

        adc_cali_curve_fitting_config_t cal_cfg = {
            .unit_id = ADC_UNIT_1,
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        if (adc_cali_create_scheme_curve_fitting(&cal_cfg, &s_adc_cali) != ESP_OK) {
            s_adc_cali = NULL;
        }
    }
}

static int adc_raw_to_mv(int raw)
{
    if (raw < 0) return -1;
    int mv = 0;
    if (s_adc_cali && adc_cali_raw_to_voltage(s_adc_cali, raw, &mv) == ESP_OK) {
        return mv;
    }
    return (raw * 3100) / 4095;
}

static void poll_power_and_light_2s(void)
{
    opengnd_hil_probe_t probe;
    opengnd_lcd_hil_refresh_probe(&probe);

    convoai_config_t cfg;
    convoai_config_get_snapshot(&cfg);

    if (probe.light_raw >= 0) {
        bool dq = cfg.dark_quiet_mode;
        if (!dq && probe.light_raw >= LIGHT_DARK_ENTER) dq = true;
        else if (dq && probe.light_raw <= LIGHT_DARK_EXIT) dq = false;
        if (dq != cfg.dark_quiet_mode) {
            convoai_config_set_dark_quiet(dq);
        }
        cfg.dark_quiet_mode = dq;
    }
    apply_backlight_brightness(convoai_config_effective_brightness(&cfg));

    s_charging = probe.charging;
    if (probe.bat_raw >= 0) {
        int adc_mv = adc_raw_to_mv(probe.bat_raw);
        if (adc_mv >= 0) {
            s_vbat_mv = (adc_mv * BOARD_BAT_DIVIDER_RATIO_NUM) / BOARD_BAT_DIVIDER_RATIO_DEN;
            /* 3.25V 3-strike Li-ion UVLO guard (`AGENTS.md §6`) */
            opengnd_power_report_vbat_mv(s_vbat_mv, probe.charging);
            if (s_vbat_mv <= 3300) {
                s_bat_pct = 0U;
            } else if (s_vbat_mv >= 4200) {
                s_bat_pct = 100U;
            } else {
                s_bat_pct = (uint8_t)(((s_vbat_mv - 3300) * 100) / (4200 - 3300));
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * Wi-Fi STA + SoftAP Provisioning & SNTP Clock Sync
 * ------------------------------------------------------------------------- */
static void start_sntp_once(void)
{
    if (s_sntp_started) return;
    esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    if (esp_netif_sntp_init(&sntp_cfg) == ESP_OK) {
        s_sntp_started = true;
    }
}

static void wifi_ev_cb(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        convoai_cloud_notify_network_ready(false);
        if (s_wifi_retries < 5) {
            s_wifi_retries++;
            esp_wifi_connect();
        } else if (s_wifi_ev) {
            xEventGroupSetBits(s_wifi_ev, WIFI_ERR_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        snprintf(s_active_ip, sizeof(s_active_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_is_ap = false;
        s_wifi_retries = 0;
        start_sntp_once();
        opengnd_fw_switcher_set_network(s_active_ssid, s_active_ip, s_is_ap);
        convoai_cloud_notify_network_ready(true);
        s_ui_dirty = true;
        if (s_wifi_ev) {
            xEventGroupSetBits(s_wifi_ev, WIFI_OK_BIT);
        }
    }
}

static void start_network(void)
{
    char ssid[64] = {0};
    char pass[sizeof(((wifi_config_t *)0)->sta.password) + 1U] = {0};
    (void)opengnd_nvs_get_str(OPENGND_NVS_KEY_WIFI_SSID, ssid, sizeof(ssid), "");
    (void)opengnd_nvs_get_str(OPENGND_NVS_KEY_WIFI_PASS, pass, sizeof(pass), "");

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    if (ssid[0] != '\0') {
        s_wifi_ev = xEventGroupCreate();
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_ev_cb, NULL, NULL);
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_ev_cb, NULL, NULL);

        wifi_config_t sta = {0};
        memcpy(sta.sta.ssid, ssid, strnlen(ssid, sizeof(sta.sta.ssid)));
        memcpy(sta.sta.password, pass, strnlen(pass, sizeof(sta.sta.password)));
        snprintf(s_active_ssid, sizeof(s_active_ssid), "%s", ssid);
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
        ESP_ERROR_CHECK(esp_wifi_start());

        EventBits_t b = xEventGroupWaitBits(s_wifi_ev, WIFI_OK_BIT | WIFI_ERR_BIT,
                                            pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));
        if (b & WIFI_OK_BIT) {
            return;
        }
        esp_wifi_stop();
    }

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t ap = {0};
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "OpenGND-ConvoAI-%02X%02X", mac[4], mac[5]);
    ap.ap.ssid_len = (uint8_t)strlen((const char *)ap.ap.ssid);
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    snprintf(s_active_ssid, sizeof(s_active_ssid), "%s", (const char *)ap.ap.ssid);
    snprintf(s_active_ip, sizeof(s_active_ip), "192.168.4.1");
    s_is_ap = true;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "SoftAP Mode Ready: '%s' -> http://192.168.4.1/", (const char *)ap.ap.ssid);
}

/* -------------------------------------------------------------------------
 * Official `opengnd_fw_switcher` Callbacks
 * ------------------------------------------------------------------------- */
static void sw_on_lang_changed(ognd_lang_t lang)
{
    convoai_config_set_lang(lang, NULL, false);
    s_ui_dirty = true;
}

static void export_switcher_hil_extras(void)
{
    opengnd_fw_switcher_status_t sw;
    opengnd_fw_switcher_get_status(&sw);
    opengnd_lcd_hil_set_extra_int("menu_selected", s_settings_row);
    opengnd_lcd_hil_set_extra_int("menu_item_count", SETTINGS_COUNT);
    opengnd_lcd_hil_set_extra_str("menu_running_slot", sw.running_partition);
    opengnd_lcd_hil_set_extra_bool("menu_other_valid", sw.other_valid);
    opengnd_lcd_hil_set_extra_str("menu_other_label", sw.other_label);
}

/* -------------------------------------------------------------------------
 * 2D Drawing Helpers (Dark-Locked OpenGND Signal Orange Palette)
 * ------------------------------------------------------------------------- */
static void fill_rounded_rect(uint16_t *fb_be, int x, int y, int w, int h, int r, uint16_t color_le)
{
    if (!fb_be || w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r == 0) {
        opengnd_lcd_hil_fill_rect(x, y, w, h, color_le);
        return;
    }
    uint16_t col_be = (uint16_t)((color_le >> 8U) | (color_le << 8U));
    int r2_4 = 4 * r * r;
    for (int dy = 0; dy < h; ++dy) {
        int py = y + dy;
        if (py < 0 || py >= OGND_LCD_H) continue;
        int inset = 0;
        int cy_rel = (dy < r) ? dy : ((dy >= h - r) ? ((h - 1) - dy) : -1);
        if (cy_rel >= 0) {
            int cy2 = 2 * r - 1 - 2 * cy_rel;
            int cy2_sq = cy2 * cy2;
            while (inset < r) {
                int cx2 = 2 * r - 1 - 2 * inset;
                if ((cx2 * cx2 + cy2_sq) <= r2_4) break;
                inset++;
            }
        }
        int x0 = x + inset;
        int x1 = x + w - inset;
        if (x0 < 0) x0 = 0;
        if (x1 > OGND_LCD_W) x1 = OGND_LCD_W;
        uint16_t *row = &fb_be[py * OGND_LCD_W];
        for (int px = x0; px < x1; ++px) {
            row[px] = col_be;
        }
    }
}

static void draw_rounded_card(uint16_t *fb_be,
                              int x, int y, int w, int h, int r,
                              uint16_t bg_col, uint16_t border_col)
{
    if (w <= 2 || h <= 2) {
        fill_rounded_rect(fb_be, x, y, w, h, r, border_col);
        return;
    }
    fill_rounded_rect(fb_be, x, y, w, h, r, border_col);
    fill_rounded_rect(fb_be, x + 1, y + 1, w - 2, h - 2, (r > 1) ? (r - 1) : 0, bg_col);
}

static void draw_centered_utf8_label(uint16_t *fb, int x, int y, int w, uint16_t col, const char *txt)
{
    int tw = opengnd_utf8_measure_width(txt);
    int tx = x + (w - tw) / 2;
    if (tx < x) tx = x;
    opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, tx, y, w, col, txt);
}

static void draw_centered_utf8_btn(uint16_t *fb,
                                   int x, int y, int w, int h,
                                   uint16_t bg_col, uint16_t bd_col, uint16_t txt_col,
                                   const char *label)
{
    draw_rounded_card(fb, x, y, w, h, 10, bg_col, bd_col);
    int tw = opengnd_utf8_measure_width(label);
    int tx = x + (w - tw) / 2;
    if (tx < x + 4) tx = x + 4;
    int ty = y + (h - OGND_UTF8_FONT_HEIGHT) / 2;
    opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, tx, ty, w - 8, txt_col, label);
}

static void draw_talk_notice(uint16_t *fb, ognd_lang_t lang, convoai_talk_error_t error)
{
    const char *message;
    switch (error) {
    case LOCAL_TALK_USB_MISSING:
    case LOCAL_TALK_LAN_LOST:
    case LOCAL_TALK_DESKTOP_MISSING:
        message = ognd_i18n_pick5(lang, "Open Desktop and connect the clock", "请打开 Desktop 并连接闹钟",
                                  "請開啟 Desktop 並連接鬧鐘", "Desktop を開いて時計を接続", "Desktop을 열고 시계를 연결하세요");
        break;
    case LOCAL_TALK_MODEL_UNAVAILABLE:
        message = ognd_i18n_pick5(lang, "Check AI service in Desktop", "请在 Desktop 检查 AI 服务",
                                  "請在 Desktop 檢查 AI 服務", "Desktop で AI 設定を確認", "Desktop에서 AI 서비스 확인");
        break;
    case LOCAL_TALK_AUDIO_UNAVAILABLE:
        message = ognd_i18n_pick5(lang, "Microphone unavailable", "麦克风暂不可用",
                                  "麥克風暫不可用", "マイクは利用できません", "마이크를 사용할 수 없음");
        break;
    case LOCAL_TALK_NO_VOICE:
        message = ognd_i18n_pick5(lang, "No speech detected", "没有听到说话",
                                  "沒有聽到說話", "音声を検出できません", "음성이 감지되지 않음");
        break;
    case LOCAL_TALK_REPLY_FAILED:
        message = ognd_i18n_pick5(lang, "Desktop reply failed", "桌面端回复失败",
                                  "桌面端回覆失敗", "デスクトップの応答に失敗", "데스크톱 응답 실패");
        break;
    default:
        message = ognd_i18n_pick5(lang, "Intercom unavailable", "对讲暂不可用",
                                  "對講暫不可用", "通話は利用できません", "대화를 사용할 수 없음");
        break;
    }
    draw_centered_utf8_btn(fb, 16, 141, 288, 35, OGND_COL_ELEVATED, OGND_COL_AMBER, OGND_COL_TEXT, message);
}

static void draw_local_talk(uint16_t *fb, ognd_lang_t lang, convoai_local_talk_phase_t phase, uint8_t mic_vu, const char *heading)
{
    const bool listening = phase == LOCAL_TALK_LISTENING;
    const bool speaking = phase == LOCAL_TALK_SPEAKING;
    const char *status = listening
        ? ognd_i18n_pick5(lang, "Listening…", "正在听你说", "正在聽你說", "聞き取り中…", "듣는 중…")
        : speaking
            ? ognd_i18n_pick5(lang, "Speaking…", "正在回复", "正在回覆", "話しています…", "말하는 중…")
            : ognd_i18n_pick5(lang, "Waiting for Desktop…", "等待桌面端回复", "等待桌面端回覆",
                              "Desktop の応答を待機中…", "데스크톱 응답 대기 중…");
    draw_rounded_card(fb, 8, CLOCK_CONTENT_Y, 304, 180 - CLOCK_CONTENT_Y, 10, OGND_COL_SURFACE, OGND_COL_GREEN);
    draw_centered_utf8_label(fb, 12, 53, 296, OGND_COL_GREEN, heading);
    draw_centered_utf8_label(fb, 12, 91, 296, OGND_COL_TEXT, status);
    if (listening) {
        draw_rounded_card(fb, 62, 122, 196, 14, 6, OGND_COL_BG, OGND_COL_BORDER);
        if (mic_vu) {
            fill_rounded_rect(fb, 65, 125, 190 * mic_vu / 100, 8, 4, OGND_COL_ORANGE);
        }
        draw_centered_utf8_btn(fb, CLOCK_TALK_X, CLOCK_ACTION_Y, CLOCK_TALK_W, CLOCK_ACTION_H,
                               OGND_COL_ORANGE, OGND_COL_ORANGE, OGND_COL_BG,
                               ognd_i18n_pick5(lang, "Send", "发送", "送出", "送信", "전송"));
    }
    draw_centered_utf8_btn(fb, CLOCK_AUX_X, CLOCK_ACTION_Y, CLOCK_AUX_W, CLOCK_ACTION_H,
                           OGND_COL_SURFACE, OGND_COL_BORDER, OGND_COL_TEXT,
                           ognd_i18n_pick5(lang, "Cancel", "取消", "取消", "キャンセル", "취소"));
}

static void start_selected_talk(void)
{
    convoai_local_talk_toggle();
}

static void draw_env_icons(int x_therm, int x_drop, int y)
{
    opengnd_lcd_hil_fill_rect(x_therm + 2, y + 0, 2, 8, OGND_COL_MUTED);
    opengnd_lcd_hil_fill_rect(x_therm + 2, y + 3, 2, 5, OGND_COL_ORANGE);
    opengnd_lcd_hil_fill_rect(x_therm, y + 7, 6, 5, OGND_COL_ORANGE);

    opengnd_lcd_hil_fill_rect(x_drop + 2, y + 1, 2, 2, OGND_COL_GREEN);
    opengnd_lcd_hil_fill_rect(x_drop + 1, y + 3, 4, 3, OGND_COL_GREEN);
    opengnd_lcd_hil_fill_rect(x_drop, y + 6, 6, 4, OGND_COL_GREEN);
    opengnd_lcd_hil_fill_rect(x_drop + 1, y + 10, 4, 2, OGND_COL_GREEN);
}

static void draw_speaker_icon(int x, int y, bool muted, uint16_t col)
{
    opengnd_lcd_hil_fill_rect(x, y + 3, 3, 4, col);
    opengnd_lcd_hil_fill_rect(x + 3, y + 2, 2, 6, col);
    opengnd_lcd_hil_fill_rect(x + 5, y + 1, 2, 8, col);
    if (muted) {
        for (int k = 0; k < 5; ++k) {
            opengnd_lcd_hil_fill_rect(x + 8 + k, y + 2 + k, 1, 1, OGND_COL_RED);
            opengnd_lcd_hil_fill_rect(x + 12 - k, y + 2 + k, 1, 1, OGND_COL_RED);
        }
    } else {
        opengnd_lcd_hil_fill_rect(x + 9, y + 3, 1, 4, col);
        opengnd_lcd_hil_fill_rect(x + 11, y + 1, 1, 8, col);
    }
}

static void draw_talk_button(uint16_t *fb, int x)
{
    const int cx = x + CLOCK_TALK_W / 2;
    const int cy = CLOCK_ACTION_Y + CLOCK_ACTION_H / 2;
    draw_rounded_card(fb, x, CLOCK_ACTION_Y, CLOCK_TALK_W, CLOCK_ACTION_H, 12,
                       OGND_COL_ORANGE, OGND_COL_ORANGE);
    draw_rounded_card(fb, cx - 9, cy - 4, 18, 12, 6, OGND_COL_ORANGE, OGND_COL_BG);
    opengnd_lcd_hil_fill_rect(cx - 9, cy - 4, 18, 3, OGND_COL_ORANGE);
    fill_rounded_rect(fb, cx - 5, cy - 13, 10, 16, 5, OGND_COL_BG);
    opengnd_lcd_hil_fill_rect(cx - 1, cy + 7, 2, 6, OGND_COL_BG);
    opengnd_lcd_hil_fill_rect(cx - 5, cy + 12, 10, 2, OGND_COL_BG);
}

enum {
    SETTINGS_LEFT = 8,
    SETTINGS_RIGHT = 312,
    SETTINGS_HEADER_HEIGHT = 39,
    SETTINGS_ROW_HEIGHT = 37,
    SETTINGS_ROW_PITCH = 39,
    SETTINGS_MINUS_X = 152,
    SETTINGS_PLUS_X = 258,
    SETTINGS_STEP_WIDTH = 48,
};

static void flush_settings(void)
{
    if (!s_vol_nvs_dirty && !s_display_nvs_dirty) return;
    convoai_config_save_local_settings(s_vol_nvs_dirty, s_display_nvs_dirty);
    s_vol_nvs_dirty = false;
    s_display_nvs_dirty = false;
}

static void set_settings_open(bool open)
{
    if (open == s_settings_open) return;
    if (!open) flush_settings();
    s_settings_open = open;
    s_settings_row = SETTINGS_VOLUME;
    s_settings_editing = false;
    s_settings_confirm = false;
    s_settings_power_selected = false;
    s_pressed_zone = CTZ_NONE;
    mark_ui_dirty();
}

static void settings_back(void)
{
    if (s_settings_confirm) {
        s_settings_confirm = false;
    } else if (s_settings_editing) {
        s_settings_editing = false;
    } else {
        set_settings_open(false);
    }
    mark_ui_dirty();
}

static void settings_change(settings_row_t row, int steps)
{
    if (row == SETTINGS_VOLUME) {
        convoai_config_adjust_local_volume(steps);
        s_vol_nvs_dirty = true;
    } else if (row == SETTINGS_BRIGHTNESS) {
        convoai_config_adjust_local_brightness(steps);
        s_display_nvs_dirty = true;
    } else if (row == SETTINGS_AUTO_BRIGHTNESS) {
        convoai_config_toggle_auto_brightness();
        s_display_nvs_dirty = true;
    }

    if (row == SETTINGS_VOLUME) {
        convoai_config_t cfg;
        convoai_config_get_snapshot(&cfg);
        convoai_audio_set_output_config(cfg.volume, cfg.muted);
    }
    s_settings_changed_us = esp_timer_get_time();
    mark_ui_dirty();
}

static void settings_move(int delta)
{
    if (!s_settings_open || delta == 0) return;
    if (s_settings_confirm) {
        s_settings_power_selected = (delta > 0);
    } else if (s_settings_editing) {
        convoai_config_t cfg;
        convoai_config_get_snapshot(&cfg);
        settings_change(s_settings_row, cfg.knob_invert ? -delta : delta);
    } else {
        s_settings_row = (s_settings_row + SETTINGS_COUNT + delta) % SETTINGS_COUNT;
    }
    mark_ui_dirty();
}

static void settings_select(bool allow_poweroff)
{
    if (!s_settings_open) return;
    if (s_settings_confirm) {
        if (s_settings_power_selected && allow_poweroff) {
            flush_settings();
            opengnd_power_shutdown();
        }
        s_settings_confirm = false;
    } else if (s_settings_row == SETTINGS_POWER) {
        s_settings_confirm = true;
        s_settings_power_selected = false;
    } else if (s_settings_row == SETTINGS_RECORDER) {
        if (convoai_rec_is_active()) {
            (void)convoai_rec_stop();
        } else {
            (void)convoai_rec_start(NULL, 0);
        }
    } else if (s_settings_row == SETTINGS_AUTO_BRIGHTNESS) {
        settings_change(s_settings_row, 0);
    } else {
        s_settings_editing = !s_settings_editing;
    }
    mark_ui_dirty();
}

static void draw_settings_step(uint16_t *fb, int x, int y, bool plus)
{
    draw_rounded_card(fb, x, y + 3, SETTINGS_STEP_WIDTH, 31, 8,
                      OGND_COL_ELEVATED, OGND_COL_BORDER);
    opengnd_lcd_hil_fill_rect(x + SETTINGS_STEP_WIDTH / 2 - 7, y + 18, 14, 2, OGND_COL_TEXT);
    if (plus) opengnd_lcd_hil_fill_rect(x + SETTINGS_STEP_WIDTH / 2 - 1, y + 12, 2, 14, OGND_COL_TEXT);
}

static void draw_settings(uint16_t *fb, const convoai_config_t *cfg)
{
    const ognd_lang_t lang = cfg->ui_lang;
    const char *power = ognd_i18n_pick5(lang, "Power off", "关机", "關機", "電源オフ", "전원 끄기");
    const char *back = ognd_i18n_pick5(lang, "Back", "返回", "返回", "戻る", "뒤로");
    const char *title = ognd_i18n_pick5(lang, "Settings", "设备设置", "裝置設定", "設定", "설정");
    const int width = SETTINGS_RIGHT - SETTINGS_LEFT;

    opengnd_lcd_hil_clear(OGND_COL_BG);
    draw_centered_utf8_btn(fb, SETTINGS_LEFT, 4, 76, 31,
                           OGND_COL_SURFACE, OGND_COL_BORDER, OGND_COL_TEXT, back);
    draw_centered_utf8_label(fb, 89, 11, 224, OGND_COL_TEXT, title);

    if (s_settings_confirm) {
        const char *prompt = ognd_i18n_pick5(lang, "Turn off the clock?", "要关闭闹钟吗？",
                                           "要關閉鬧鐘嗎？", "電源を切りますか？", "전원을 끌까요?");
        const char *cancel = ognd_i18n_pick5(lang, "Cancel", "取消", "取消", "キャンセル", "취소");
        draw_rounded_card(fb, SETTINGS_LEFT, 64, width, 157, 10, OGND_COL_SURFACE, OGND_COL_BORDER);
        draw_centered_utf8_label(fb, 16, 105, 288, OGND_COL_TEXT, prompt);
        draw_centered_utf8_btn(fb, 16, 165, 136, 47, OGND_COL_ELEVATED,
                               s_settings_power_selected ? OGND_COL_BORDER : OGND_COL_ORANGE,
                               OGND_COL_TEXT, cancel);
        draw_centered_utf8_btn(fb, 168, 165, 136, 47, OGND_COL_DARK_RED,
                               s_settings_power_selected ? OGND_COL_ORANGE : OGND_COL_RED,
                               OGND_COL_TEXT, power);
        return;
    }

    convoai_storage_status_t stor;
    convoai_storage_get_status(&stor);

    const char *labels[SETTINGS_COUNT] = {
        [SETTINGS_VOLUME] = ognd_i18n_pick5(lang, "Volume", "声音大小", "音量大小", "音量", "음량"),
        [SETTINGS_BRIGHTNESS] = ognd_i18n_pick5(lang, "Brightness", "屏幕亮度", "螢幕亮度", "画面の明るさ", "화면 밝기"),
        [SETTINGS_AUTO_BRIGHTNESS] = ognd_i18n_pick5(lang, "Auto brightness", "自动亮度", "自動亮度", "明るさ自動調整", "자동 밝기"),
        [SETTINGS_RECORDER] = ognd_i18n_pick5(lang, "TF Recorder", "TF 卡录音", "TF 卡錄音", "TF録音", "TF 녹음"),
        [SETTINGS_POWER] = ognd_i18n_pick5(lang, "Power", "电源", "電源", "電源", "전원"),
    };

    for (int row = 0; row < SETTINGS_COUNT; ++row) {
        const int y = SETTINGS_HEADER_HEIGHT + row * SETTINGS_ROW_PITCH;
        const bool selected = row == s_settings_row;
        const uint16_t fill = selected
            ? (s_settings_editing ? OGND_COL_DARK_ORANGE : OGND_COL_ELEVATED)
            : OGND_COL_SURFACE;
        draw_rounded_card(fb, SETTINGS_LEFT, y, width, SETTINGS_ROW_HEIGHT, 9,
                           fill, selected ? OGND_COL_ORANGE : OGND_COL_BORDER);
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 20, y + 10, 128,
                               OGND_COL_TEXT, labels[row]);
        if (row == SETTINGS_VOLUME || row == SETTINGS_BRIGHTNESS) {
            const unsigned pct = row == SETTINGS_VOLUME
                ? cfg->volume : convoai_config_effective_brightness(cfg);
            char value[8];
            snprintf(value, sizeof(value), "%u%%", pct);
            draw_settings_step(fb, SETTINGS_MINUS_X, y, false);
            draw_settings_step(fb, SETTINGS_PLUS_X, y, true);
            uint16_t text_color = cfg->muted && row == SETTINGS_VOLUME ? OGND_COL_MUTED : OGND_COL_TEXT;
            draw_centered_utf8_label(fb, SETTINGS_MINUS_X + SETTINGS_STEP_WIDTH, y + 10,
                                     SETTINGS_PLUS_X - (SETTINGS_MINUS_X + SETTINGS_STEP_WIDTH),
                                     text_color, value);
        } else if (row == SETTINGS_AUTO_BRIGHTNESS) {
            const char *status = cfg->auto_brightness
                ? ognd_i18n_pick5(lang, "On", "开启", "開啟", "オン", "켜짐")
                : ognd_i18n_pick5(lang, "Off", "关闭", "關閉", "オフ", "꺼짐");
            draw_centered_utf8_btn(fb, 224, y + 3, 82, 31,
                                   cfg->auto_brightness ? OGND_COL_DARK_ORANGE : OGND_COL_ELEVATED,
                                   cfg->auto_brightness ? OGND_COL_ORANGE : OGND_COL_BORDER,
                                   OGND_COL_TEXT, status);
        } else if (row == SETTINGS_RECORDER) {
            char rec_lbl[32];
            if (stor.rec_active) {
                snprintf(rec_lbl, sizeof(rec_lbl), "STOP %02lu:%02lu",
                         (unsigned long)(stor.rec_elapsed_s / 60U),
                         (unsigned long)(stor.rec_elapsed_s % 60U));
            } else if (!stor.sdcard_mounted) {
                snprintf(rec_lbl, sizeof(rec_lbl), "%s",
                         ognd_i18n_pick5(lang, "No TF", "未插卡", "無TF卡", "SDなし", "TF없음"));
            } else {
                snprintf(rec_lbl, sizeof(rec_lbl), "%s (%luMB)",
                         ognd_i18n_pick5(lang, "REC", "录音", "錄音", "録音", "녹음"),
                         (unsigned long)stor.sdcard_free_mb);
            }
            draw_centered_utf8_btn(fb, 162, y + 3, 144, 31,
                                   stor.rec_active ? OGND_COL_DARK_RED : OGND_COL_ELEVATED,
                                   stor.rec_active ? OGND_COL_RED : (stor.sdcard_mounted ? OGND_COL_ORANGE : OGND_COL_BORDER),
                                   OGND_COL_TEXT, rec_lbl);
        } else {
            draw_centered_utf8_btn(fb, 204, y + 3, 102, 31,
                                   OGND_COL_DARK_RED, OGND_COL_RED, OGND_COL_TEXT, power);
        }
    }
}

/* -------------------------------------------------------------------------
 * 320x240 Dark-Locked ConvoAI UI Renderer
 * ------------------------------------------------------------------------- */
static void render_convoai_ui(void)
{
    static uint16_t *s_avatar_be = NULL;
    if (!s_avatar_be) {
        s_avatar_be = (uint16_t *)heap_caps_malloc(
            CONVOAI_AVATAR_PIXELS * 2U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_avatar_be) {
            s_avatar_be = (uint16_t *)malloc(CONVOAI_AVATAR_PIXELS * 2U);
        }
    }

    opengnd_lcd_hil_lock();
    opengnd_lcd_hil_set_network(s_active_ssid, s_active_ip, s_is_ap);
    opengnd_fw_switcher_set_network(s_active_ssid, s_active_ip, s_is_ap);

    // Guard the shared snapshots with the LCD lock and keep them off the HIL task stack.
    static convoai_config_t cfg;
    convoai_config_get_snapshot(&cfg);
    opengnd_lcd_hil_set_extra_str("local_talk_role", convoai_persona_wire_id(cfg.live_persona_id));
    opengnd_lcd_hil_set_extra_str("live_persona_id", cfg.live_persona_id);
    opengnd_lcd_hil_set_extra_str("role_display_name", cfg.role_display_name);
    opengnd_lcd_hil_set_extra_bool("device_paired", cfg.device_token[0] != '\0');
    opengnd_lcd_hil_set_extra_int("brightness_pct", cfg.brightness_pct);
    opengnd_lcd_hil_set_extra_int("effective_brightness", convoai_config_effective_brightness(&cfg));
    opengnd_lcd_hil_set_extra_bool("auto_brightness", cfg.auto_brightness);
    opengnd_lcd_hil_set_extra_bool("settings_confirm_power", s_settings_confirm);
    if (s_settings_open) {
        opengnd_lcd_hil_set_ui_state("SETTINGS_MENU");
        opengnd_lcd_hil_set_extra_str("ui_lang",
                                      cfg.ui_lang_raw[0] ? cfg.ui_lang_raw : ognd_lang_to_str(cfg.ui_lang));
        opengnd_lcd_hil_set_extra_int("volume", cfg.volume);
        export_switcher_hil_extras();
        draw_settings(opengnd_lcd_hil_get_fb(), &cfg);
        opengnd_lcd_hil_flush();
        opengnd_lcd_hil_unlock();
        return;
    }

    static convoai_runtime_snapshot_t rt;
    convoai_cloud_get_snapshot(&rt);

    opengnd_hil_probe_t probe;
    opengnd_lcd_hil_get_probe(&probe);

    uint8_t mic_vu = 0U;
    uint8_t spk_vu = 0U;
    convoai_audio_get_vu(&mic_vu, &spk_vu);
    if (rt.transport == CONVOAI_TRANSPORT_HIL_SIM && rt.ui_state == CONVOAI_UI_LIVE) {
        mic_vu = 42U;
        spk_vu = 68U;
    }

    convoai_talk_error_t talk_error;
    const convoai_local_talk_phase_t local_phase = convoai_local_talk_view(&talk_error);
    const convoai_local_talk_transport_t local_transport = convoai_local_talk_transport();
    ognd_lang_t lang = cfg.ui_lang;
    const convoai_persona_def_t *active_p = convoai_persona_get_active();

    const char *ui_state_s = local_phase != LOCAL_TALK_IDLE
        ? "CONVOAI_LOCAL_TALK" : convoai_ui_state_str(rt.ui_state);
    opengnd_lcd_hil_set_ui_state(ui_state_s);
    opengnd_lcd_hil_set_extra_str("ui_lang", cfg.ui_lang_raw[0] ? cfg.ui_lang_raw : ognd_lang_to_str(lang));
    opengnd_lcd_hil_set_extra_bool("task_image_waiting", convoai_tasks_image_waiting());
    opengnd_lcd_hil_set_extra_str("transport", local_phase != LOCAL_TALK_IDLE
                                  ? (local_transport == LOCAL_TALK_LAN ? "lan_local" : "usb_local")
                                  : convoai_transport_str(rt.transport));
    opengnd_lcd_hil_set_extra_str("agora_state", (rt.agora_connected ? "connected" : "idle"));
    char device_mac[18];
    convoai_format_device_mac_colon(device_mac, sizeof(device_mac));
    opengnd_lcd_hil_set_extra_str("device_mac", device_mac);
    opengnd_lcd_hil_set_extra_bool("talk_unavailable", rt.talk_unavailable || talk_error != LOCAL_TALK_NO_ERROR);
    opengnd_lcd_hil_set_extra_bool("has_agora_license", false);
    opengnd_lcd_hil_set_extra_bool("ws_push_connected", rt.ws_push_connected);
    opengnd_lcd_hil_set_extra_bool("station_connected", rt.station_connected);
    opengnd_lcd_hil_set_extra_int("session_http_status", rt.session_http_status);
    opengnd_lcd_hil_set_extra_str("cloud_status_note", rt.status_note);
    opengnd_lcd_hil_set_extra_int("volume", (int)cfg.volume);
    opengnd_lcd_hil_set_extra_bool("muted", cfg.muted);
    opengnd_lcd_hil_set_extra_int("vbat_mv", s_vbat_mv);
    opengnd_lcd_hil_set_extra_int("bat_pct", (int)s_bat_pct);
    opengnd_lcd_hil_set_extra_bool("charging", s_charging);
    convoai_storage_status_t stor_st;
    convoai_storage_get_status(&stor_st);
    opengnd_lcd_hil_set_extra_bool("sdcard_mounted", stor_st.sdcard_mounted);
    opengnd_lcd_hil_set_extra_int("sdcard_total_mb", (int)stor_st.sdcard_total_mb);
    opengnd_lcd_hil_set_extra_int("sdcard_free_mb", (int)stor_st.sdcard_free_mb);
    opengnd_lcd_hil_set_extra_bool("recording_active", stor_st.rec_active);
    opengnd_lcd_hil_set_extra_int("alarm_count", (int)stor_st.alarm_count);
    opengnd_lcd_hil_set_extra_bool("timer_active", stor_st.timer_active);
    opengnd_lcd_hil_set_extra_int("timer_remaining_s", (int)stor_st.timer_remaining_s);
    export_switcher_hil_extras();

    uint16_t *fb = opengnd_lcd_hil_get_fb();
    if (rt.ui_state == CONVOAI_UI_IDLE && local_phase == LOCAL_TALK_IDLE && convoai_tasks_open()) {
        opengnd_lcd_hil_set_ui_state(convoai_tasks_draw(fb, lang));
        opengnd_lcd_hil_flush();
        opengnd_lcd_hil_unlock();
        return;
    }
    opengnd_lcd_hil_clear(OGND_COL_BG);

    /* ---------------------------------------------------------------------
     * 1. Top Status Bar (y=0..25, divider at y=26)
     * --------------------------------------------------------------------- */
    char temp_str[16] = "--.-C";
    char rh_str[12] = "--%";
    if (probe.env_valid) {
        snprintf(temp_str, sizeof(temp_str), "%.1fC", (double)probe.temp_c);
        snprintf(rh_str, sizeof(rh_str), "%.0f%%", (double)probe.rh_pct);
    }
    draw_env_icons(6, 56, 12);
    opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 16, 12, 38, OGND_COL_TEXT, temp_str);
    opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 66, 12, 38, OGND_COL_MUTED, rh_str);

    /* Status / Transport pill (x=108..172) */
    {
        char badge_lbl[16] = "READY";
        uint16_t b_bg = OGND_COL_SURFACE;
        uint16_t b_bd = OGND_COL_BORDER;
        uint16_t b_fg = OGND_COL_MUTED;
        if (stor_st.rec_active) {
            snprintf(badge_lbl, sizeof(badge_lbl), "REC %02lu:%02lu",
                     (unsigned long)(stor_st.rec_elapsed_s / 60U),
                     (unsigned long)(stor_st.rec_elapsed_s % 60U));
            b_bg = OGND_COL_DARK_RED; b_bd = OGND_COL_RED; b_fg = OGND_COL_RED;
        } else if (stor_st.timer_active) {
            snprintf(badge_lbl, sizeof(badge_lbl), "%02lu:%02lu",
                     (unsigned long)(stor_st.timer_remaining_s / 60U),
                     (unsigned long)(stor_st.timer_remaining_s % 60U));
            b_bg = OGND_COL_DARK_ORANGE; b_bd = OGND_COL_ORANGE; b_fg = OGND_COL_ORANGE;
        } else if (local_phase != LOCAL_TALK_IDLE || (rt.ui_state != CONVOAI_UI_LIVE
                                                && rt.ui_state != CONVOAI_UI_CONNECTING)) {
            const char *link = local_transport == LOCAL_TALK_LAN ? "LAN"
                               : local_transport == LOCAL_TALK_USB ? "USB"
                               : (rt.station_connected ? "Wi-Fi" : "LOCAL");
            snprintf(badge_lbl, sizeof(badge_lbl), "%s", link);
            if (local_transport == LOCAL_TALK_USB || local_transport == LOCAL_TALK_LAN || rt.station_connected) {
                b_bg = OGND_COL_DARK_GREEN; b_bd = OGND_COL_GREEN; b_fg = OGND_COL_GREEN;
            }
        } else if (rt.ui_state == CONVOAI_UI_LIVE) {
            snprintf(badge_lbl, sizeof(badge_lbl), "%s",
                     (rt.transport == CONVOAI_TRANSPORT_EDGE_WS) ? "CLOUD WS" : "SIM");
            b_bg = (rt.transport == CONVOAI_TRANSPORT_EDGE_WS) ? OGND_COL_DARK_ORANGE : OGND_COL_DARK_GREEN;
            b_bd = (rt.transport == CONVOAI_TRANSPORT_EDGE_WS) ? OGND_COL_AMBER : OGND_COL_GREEN;
            b_fg = b_bd;
        } else if (rt.ui_state == CONVOAI_UI_CONNECTING) {
            snprintf(badge_lbl, sizeof(badge_lbl), "DIALING");
            b_bg = OGND_COL_DARK_ORANGE; b_bd = OGND_COL_ORANGE; b_fg = OGND_COL_ORANGE;
        } else if (rt.ws_push_connected) {
            snprintf(badge_lbl, sizeof(badge_lbl), "CLOUD");
            b_bg = OGND_COL_DARK_GREEN; b_bd = OGND_COL_GREEN; b_fg = OGND_COL_GREEN;
        }
        draw_rounded_card(fb, 108, 8, 62, 20, 6, b_bg, b_bd);
        int bw = opengnd_utf8_measure_width_12px(badge_lbl);
        int bx = 108 + ((62 - bw) > 0 ? (62 - bw) / 2 : 0);
        opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, bx, 12, 58, b_fg, badge_lbl);
    }

    /* Battery % pill (x=174..220) */
    {
        char bat_str[12] = "--%";
        uint16_t bat_col = OGND_COL_MUTED;
        if (s_vbat_mv > 2400) {
            snprintf(bat_str, sizeof(bat_str), s_charging ? "+%u%%" : "%u%%", (unsigned)s_bat_pct);
            bat_col = s_charging ? OGND_COL_GREEN
                                 : ((s_bat_pct <= 18U) ? OGND_COL_RED
                                                       : ((s_bat_pct <= 40U) ? OGND_COL_AMBER : OGND_COL_GREEN));
        }
        draw_rounded_card(fb, 174, 8, 46, 20, 6, OGND_COL_SURFACE, OGND_COL_BORDER);
        int bw = opengnd_utf8_measure_width_12px(bat_str);
        int bx = 174 + ((46 - bw) > 0 ? (46 - bw) / 2 : 0);
        opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, bx, 12, 44, bat_col, bat_str);
    }

    draw_rounded_card(fb, CLOCK_MUTE_X, CLOCK_TOP_BUTTON_Y, CLOCK_TOP_BUTTON_W, CLOCK_TOP_BUTTON_H, 8,
                      cfg.muted ? OGND_COL_DARK_RED : OGND_COL_SURFACE,
                      cfg.muted ? OGND_COL_RED : OGND_COL_BORDER);
    draw_speaker_icon(CLOCK_MUTE_X + 16, 13, cfg.muted, cfg.muted ? OGND_COL_RED : OGND_COL_TEXT);

    draw_rounded_card(fb, CLOCK_SETTINGS_X, CLOCK_TOP_BUTTON_Y, CLOCK_TOP_BUTTON_W, CLOCK_TOP_BUTTON_H, 8,
                      OGND_COL_ELEVATED, OGND_COL_BORDER);
    const int gear_x = CLOCK_SETTINGS_X + CLOCK_TOP_BUTTON_W / 2;
    fill_rounded_rect(fb, gear_x - 8, 10, 16, 16, 4, OGND_COL_TEXT);
    opengnd_lcd_hil_fill_rect(gear_x - 2, 8, 4, 20, OGND_COL_TEXT);
    opengnd_lcd_hil_fill_rect(gear_x - 10, 16, 20, 4, OGND_COL_TEXT);
    fill_rounded_rect(fb, gear_x - 4, 14, 8, 8, 3, OGND_COL_ELEVATED);

    opengnd_lcd_hil_fill_rect(8, CLOCK_HEADER_BOTTOM, 304, 1,
                              (rt.ui_state == CONVOAI_UI_LIVE)
                                  ? OGND_COL_GREEN
                                  : ((rt.ui_state == CONVOAI_UI_INTERCOM) ? OGND_COL_ORANGE : OGND_COL_BORDER));

    if (local_phase != LOCAL_TALK_IDLE) {
        draw_local_talk(fb, lang, local_phase, mic_vu, convoai_role_display_name(&cfg, active_p));
        opengnd_lcd_hil_flush();
        opengnd_lcd_hil_unlock();
        return;
    }

    /* ---------------------------------------------------------------------
     * 2A. CONVOAI_INTERCOM View (Cloud Push / Briefing Card)
     * --------------------------------------------------------------------- */
    if (rt.ui_state == CONVOAI_UI_INTERCOM) {
        draw_rounded_card(fb, 8, CLOCK_CONTENT_Y, 304, 180 - CLOCK_CONTENT_Y, 10,
                          OGND_COL_SURFACE, OGND_COL_ORANGE);
        fill_rounded_rect(fb, 14, 45, 72, 18, 4, OGND_COL_DARK_ORANGE);
        opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 18, 48, 66, OGND_COL_ORANGE, "INTERCOM");
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 92, 46, 212, OGND_COL_TEXT,
                               rt.intercom_title[0] ? rt.intercom_title : "Clock Brief");
        opengnd_lcd_hil_fill_rect(14, 66, 292, 1, OGND_COL_BORDER);

        int tot_lines = 0;
        opengnd_utf8_draw_box(fb, OGND_LCD_W, OGND_LCD_H,
                              14, 69, 288, 108,
                              OGND_COL_TEXT,
                              rt.intercom_body[0] ? rt.intercom_body : "...",
                              rt.intercom_scroll, OGND_UTF8_DEFAULT_LINE_GAP, &tot_lines);
        convoai_cloud_set_intercom_total_lines(tot_lines);

        if (tot_lines > 6) {
            opengnd_lcd_hil_fill_rect(306, 71, 2, 104, OGND_COL_BORDER);
            int thumb_h = (104 * 6) / tot_lines;
            if (thumb_h < 14) thumb_h = 14;
            int max_sc = tot_lines - 6;
            int sc = (rt.intercom_scroll > max_sc) ? max_sc : rt.intercom_scroll;
            int thumb_y = 71 + ((104 - thumb_h) * sc) / max_sc;
            opengnd_lcd_hil_fill_rect(306, thumb_y, 2, thumb_h, OGND_COL_ORANGE);
        }

        draw_talk_button(fb, CLOCK_TALK_X);
        draw_centered_utf8_btn(fb, CLOCK_AUX_X, CLOCK_ACTION_Y, CLOCK_AUX_W, CLOCK_ACTION_H,
                               OGND_COL_SURFACE, OGND_COL_BORDER, OGND_COL_TEXT,
                               ognd_i18n_pick5(lang, "Dismiss", "返回", "返回", "閉じる", "닫기"));

        if (talk_error != LOCAL_TALK_NO_ERROR || rt.talk_unavailable) draw_talk_notice(fb, lang, talk_error);
        opengnd_lcd_hil_flush();
        opengnd_lcd_hil_unlock();
        return;
    }

    const bool home = rt.ui_state == CONVOAI_UI_IDLE;
    bool ai_talking = (rt.ui_state == CONVOAI_UI_LIVE && spk_vu >= 10U);
    bool happy_now = (esp_timer_get_time() < s_pet_happy_until_us);
    uint16_t m_bd = (rt.ui_state == CONVOAI_UI_LIVE)
                        ? (ai_talking ? OGND_COL_GREEN : OGND_COL_ORANGE)
                        : OGND_COL_BORDER;
    draw_rounded_card(fb, 8, CLOCK_CONTENT_Y, 94, 180 - CLOCK_CONTENT_Y, 10, CONVOAI_AVATAR_STAGE_LE, m_bd);

    convoai_avatar_frame_t av_frame = CONVOAI_AV_FRAME_IDLE;
    if (happy_now) {
        av_frame = CONVOAI_AV_FRAME_HAPPY;
    } else if (rt.ui_state == CONVOAI_UI_LIVE) {
        if (spk_vu >= 38U) av_frame = CONVOAI_AV_FRAME_SPEAK_HIGH;
        else if (spk_vu >= 10U || (s_anim_phase % 4U) == 0U) av_frame = CONVOAI_AV_FRAME_SPEAK_LOW;
    } else if ((s_anim_phase % 9U) == 0U) {
        av_frame = CONVOAI_AV_FRAME_BLINK;
    }

    const char *eff_av_id = active_p->avatar_id;
    if (s_avatar_be) {
        convoai_avatar_render_be(eff_av_id, av_frame, s_avatar_be, CONVOAI_AVATAR_PIXELS);
        opengnd_lcd_hil_blit_rgb565_be(15, home ? 52 : 47, CONVOAI_AVATAR_W, CONVOAI_AVATAR_H, s_avatar_be);
    }

    draw_centered_utf8_label(fb, 10, home ? 146 : 137, 90, OGND_COL_TEXT,
                             convoai_role_display_name(&cfg, active_p));
    if (!home) {
        const char *st_pill = (rt.ui_state == CONVOAI_UI_LIVE)
                                  ? (ai_talking ? "SPEAK" : "LISTEN")
                                  : ((rt.ui_state == CONVOAI_UI_CONNECTING) ? "DIAL" : active_p->short_tag);
        uint16_t p_bg = (rt.ui_state == CONVOAI_UI_LIVE)
                            ? (ai_talking ? OGND_COL_DARK_GREEN : OGND_COL_DARK_ORANGE)
                            : OGND_COL_ELEVATED;
        uint16_t p_fg = (rt.ui_state == CONVOAI_UI_LIVE)
                            ? (ai_talking ? OGND_COL_GREEN : OGND_COL_ORANGE)
                            : OGND_COL_MUTED;
        draw_rounded_card(fb, 14, 162, 82, 14, 4, p_bg, OGND_COL_BORDER);
        int sw = opengnd_utf8_measure_width_12px(st_pill);
        int sx = 14 + ((82 - sw) > 0 ? (82 - sw) / 2 : 0);
        opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, sx, 163, 78, p_fg, st_pill);
    }

    /* ---------------------------------------------------------------------
     * 4. Right Console Stage (x=108, y=58, w=204, h=122)
     * --------------------------------------------------------------------- */
    uint16_t r_bd = (rt.ui_state == CONVOAI_UI_LIVE) ? OGND_COL_GREEN
                    : ((rt.ui_state == CONVOAI_UI_CONNECTING) ? OGND_COL_ORANGE : OGND_COL_BORDER);
    if (home) {
        draw_rounded_card(fb, HOME_TASK_X, CLOCK_CONTENT_Y, HOME_TASK_W, HOME_CLOCK_H, 10, OGND_COL_SURFACE, r_bd);
    } else {
        draw_rounded_card(fb, 108, 58, 204, 122, 10, OGND_COL_SURFACE, r_bd);
    }

    if (rt.ui_state == CONVOAI_UI_LIVE) {
        /* Call Header + MM:SS Elapsed Timer */
        char dur_s[16];
        snprintf(dur_s, sizeof(dur_s), "%02lu:%02lu",
                 (unsigned long)(rt.call_elapsed_s / 60U),
                 (unsigned long)(rt.call_elapsed_s % 60U));
        const char *live_hdr = ai_talking
                                   ? ognd_i18n_pick5(lang, "AI Speaking", "AI 正在说话", "AI 正在說話", "AI 発話中", "AI 말하기")
                                   : ognd_i18n_pick5(lang, "Listening...", "实时聆听中...", "即時聆聽中...", "聞き取り中...", "듣는 중...");
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 116, 64, 136,
                               ai_talking ? OGND_COL_GREEN : OGND_COL_ORANGE, live_hdr);
        draw_rounded_card(fb, 256, 63, 48, 18, 4, OGND_COL_ELEVATED, OGND_COL_BORDER);
        int dw = opengnd_utf8_measure_width_12px(dur_s);
        int dx = 256 + ((48 - dw) > 0 ? (48 - dw) / 2 : 0);
        opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, dx, 66, 44, OGND_COL_TEXT, dur_s);

        /* MIC Uplink VU Bar (y=88) */
        opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 116, 90, 28,
                                    convoai_audio_is_mic_muted() ? OGND_COL_RED : OGND_COL_ORANGE, "MIC");
        draw_rounded_card(fb, 146, 87, 158, 16, 4, OGND_COL_BG, OGND_COL_BORDER);
        int mic_bars = (int)((mic_vu * 12U) / 100U);
        if (mic_bars == 0 && mic_vu > 2U) mic_bars = 1;
        if (mic_bars > 12) mic_bars = 12;
        for (int b = 0; b < mic_bars; ++b) {
            uint16_t c = (b >= 10) ? OGND_COL_RED : OGND_COL_ORANGE;
            opengnd_lcd_hil_fill_rect(150 + b * 12 + 1, 90, 9, 10, c);
        }

        /* SPK Downlink VU Bar (y=110) */
        opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 116, 112, 28, OGND_COL_GREEN, "SPK");
        draw_rounded_card(fb, 146, 109, 158, 16, 4, OGND_COL_BG, OGND_COL_BORDER);
        int spk_bars = (int)((spk_vu * 12U) / 100U);
        if (spk_bars == 0 && spk_vu > 2U) spk_bars = 1;
        if (spk_bars > 12) spk_bars = 12;
        for (int b = 0; b < spk_bars; ++b) {
            opengnd_lcd_hil_fill_rect(150 + b * 12 + 1, 112, 9, 10, OGND_COL_GREEN);
        }

        /* Caption / Codec & Volume Line */
        char cap_buf[160];
        if (rt.live_caption[0]) {
            snprintf(cap_buf, sizeof(cap_buf), "%.159s", rt.live_caption);
        } else {
            snprintf(cap_buf, sizeof(cap_buf), "16kHz Full-Duplex · Vol %u%%", (unsigned)cfg.volume);
        }
        opengnd_utf8_draw_box(fb, OGND_LCD_W, OGND_LCD_H,
                              116, 132, 188, 40,
                              OGND_COL_MUTED, cap_buf, 0, OGND_UTF8_DEFAULT_LINE_GAP, NULL);
    } else if (rt.ui_state == CONVOAI_UI_CONNECTING) {
        draw_centered_utf8_label(fb, 114, 78, 192, OGND_COL_ORANGE,
                                 ognd_i18n_pick5(lang,
                                                 "Connecting to cloud voice...",
                                                 "正在连接云端语音...",
                                                 "正在連接雲端語音...",
                                                 "クラウド音声に接続中...",
                                                 "클라우드 음성 연결 중..."));
        draw_rounded_card(fb, 124, 110, 172, 14, 5, OGND_COL_BG, OGND_COL_ORANGE);
        int seg = (int)(s_anim_phase % 6U);
        opengnd_lcd_hil_fill_rect(128 + seg * 26, 113, 32, 8, OGND_COL_ORANGE);
        draw_centered_utf8_label(fb, 114, 138, 192, OGND_COL_MUTED,
                                 convoai_persona_localized_desc(active_p, lang));
    } else {
        /* CONVOAI_UI_IDLE: 28px Large Digital Clock + Persona Card */
        time_t now = time(NULL);
        struct tm lt = {0};
        localtime_r(&now, &lt);
        char clock_s[16] = "07:30";
        char date_s[32] = "";
        if (lt.tm_year >= 120) {
            int hh = lt.tm_hour;
            const char *ampm = "";
            if (!cfg.time_24h) {
                ampm = (hh >= 12) ? " PM" : " AM";
                hh = hh % 12;
                if (hh == 0) hh = 12;
            }
            snprintf(clock_s, sizeof(clock_s), "%02d:%02d", hh, lt.tm_min);
            snprintf(date_s, sizeof(date_s), "%04d-%02d-%02d%s",
                     lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, ampm);
        }

        int cw = opengnd_utf8_measure_width_28px(clock_s);
        int cx = HOME_TASK_X + (HOME_TASK_W - cw) / 2;
        opengnd_utf8_draw_line_28px(fb, OGND_LCD_W, OGND_LCD_H, cx, 46, 196, OGND_COL_TEXT, clock_s);

        int dw = opengnd_utf8_measure_width_12px(date_s);
        int dx = HOME_TASK_X + (HOME_TASK_W - dw) / 2;
        opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, dx, 85, 196, OGND_COL_MUTED, date_s);

        char task_lines[CONVOAI_TASK_ROWS][CONVOAI_TASK_LINE_BYTES];
        convoai_local_talk_tasks_snapshot(task_lines);
        convoai_tasks_preview(task_lines, CONVOAI_TASK_ROWS);
        draw_rounded_card(fb, HOME_TASK_X, HOME_TASK_Y, HOME_TASK_W, HOME_TASK_H, 10, OGND_COL_ELEVATED,
                          stor_st.ringing ? OGND_COL_ORANGE : OGND_COL_BORDER);
        if (stor_st.ringing) {
            opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 122, 122, 176, OGND_COL_ORANGE,
                ognd_i18n_pick5(lang, "Alarm Ringing", "闹钟响铃中", "鬧鐘響鈴中", "アラーム", "알람"));
            opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 122, 152, 176, OGND_COL_TEXT,
                stor_st.ringing_label[0] ? stor_st.ringing_label : "Alarm");
            opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 122, 186, 176, OGND_COL_MUTED,
                ognd_i18n_pick5(lang, "Tap or press knob", "轻触或拍旋钮关闭", "輕觸或拍旋鈕關閉", "タップで停止", "탭하여 종료"));
        } else {
            opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 122, 120, 176, OGND_COL_ORANGE,
                ognd_i18n_pick5(lang, "Tasks", "任务列表", "工作列表", "タスク", "작업"));
            if (!task_lines[0][0]) {
                opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 122, 148, 176, OGND_COL_MUTED,
                    ognd_i18n_pick5(lang, "No recent tasks", "暂无任务", "暫無工作", "タスクなし", "작업 없음"));
                opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 122, 178, 178, OGND_COL_MUTED,
                    ognd_i18n_pick5(lang, "Tap mic to talk", "按橘键说话·设闹钟", "按橘鍵說話·設鬧鐘", "マイクで会話", "마이크로 대화"));
            }
            for (int i = 0; i < CONVOAI_TASK_ROWS && task_lines[i][0]; ++i) {
                char *title = strstr(task_lines[i], " · ");
                title = title && title[strlen(" · ")] ? title + strlen(" · ") : task_lines[i];
                char preview[CONVOAI_TASK_LINE_BYTES + 4];
                snprintf(preview, sizeof(preview), "%s", title);
                if (opengnd_utf8_measure_width(preview) > 178) {
                    size_t end = strlen(preview);
                    do {
                        do { --end; } while (end && ((unsigned char)preview[end] & 0xc0) == 0x80);
                        strcpy(preview + end, "...");
                    } while (end && opengnd_utf8_measure_width(preview) > 178);
                }
                opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 122, 143 + i * 28, 178, OGND_COL_TEXT, preview);
            }
        }
    }

    /* ---------------------------------------------------------------------
     * 5. Bottom Action Capsule Bar (y=186..230)
     * --------------------------------------------------------------------- */
    if (rt.ui_state == CONVOAI_UI_LIVE) {
        bool mm = convoai_audio_is_mic_muted();
        draw_centered_utf8_btn(fb, 8, CLOCK_ACTION_Y, 146, CLOCK_ACTION_H,
                               mm ? OGND_COL_DARK_ORANGE : OGND_COL_SURFACE,
                               mm ? OGND_COL_ORANGE : OGND_COL_BORDER,
                               mm ? OGND_COL_ORANGE : OGND_COL_TEXT,
                               mm ? ognd_i18n_pick5(lang, "Mic Muted", "麦克已静音", "麥克已靜音", "マイク消音", "마이크 음소거")
                                  : ognd_i18n_pick5(lang, "Mute Mic", "静音麦克", "靜音麥克", "マイクミュート", "마이크 끄기"));
        draw_centered_utf8_btn(fb, 162, CLOCK_ACTION_Y, 150, CLOCK_ACTION_H,
                               OGND_COL_DARK_RED, OGND_COL_RED, OGND_COL_RED,
                               ognd_i18n_pick5(lang, "End Call (IO14)", "挂断通话 (IO14)", "掛斷通話 (IO14)", "通話終了 (IO14)", "통화 종료 (IO14)"));
    } else if (rt.ui_state == CONVOAI_UI_CONNECTING) {
        draw_centered_utf8_btn(fb, 8, CLOCK_ACTION_Y, 304, CLOCK_ACTION_H,
                               OGND_COL_DARK_RED, OGND_COL_RED, OGND_COL_RED,
                               ognd_i18n_pick5(lang, "Cancel (IO14 / SW3)", "取消连接 (IO14 / SW3)", "取消連線 (IO14 / SW3)", "キャンセル", "연결 취소"));
    } else {
        draw_talk_button(fb, CLOCK_HOME_TALK_X);

    }

    if (talk_error != LOCAL_TALK_NO_ERROR || rt.talk_unavailable) draw_talk_notice(fb, lang, talk_error);
    opengnd_lcd_hil_flush();
    opengnd_lcd_hil_unlock();
}

/* -------------------------------------------------------------------------
 * USB Serial JTAG HIL Action Callback (`@@HIL:ACTION:<name>@@`)
 * ------------------------------------------------------------------------- */
static cJSON *decode_usb_config(const char *encoded)
{
    /* Room for JSON keys and escaped bytes from both Wi-Fi fields. */
    unsigned char decoded[640];
    size_t decoded_len = 0;
    if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1U, &decoded_len,
                              (const unsigned char *)encoded, strlen(encoded)) != 0) {
        return NULL;
    }
    decoded[decoded_len] = '\0';
    return cJSON_ParseWithLengthOpts((const char *)decoded, decoded_len + 1U, NULL, true);
}

static bool save_usb_wifi(const char *encoded)
{
    cJSON *json = decode_usb_config(encoded);
    const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "wifi_ssid"));
    const char *pass = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "wifi_pass"));
    const size_t ssid_max = sizeof(((wifi_config_t *)0)->sta.ssid);
    const size_t pass_max = sizeof(((wifi_config_t *)0)->sta.password);
    const size_t pass_len = pass ? strlen(pass) : 0U;
    bool valid = ssid && ssid[0] && strlen(ssid) <= ssid_max && pass;
    valid = valid && (pass_len == 0U ||
                       (pass_len >= 8U && pass_len < pass_max) ||
                       (pass_len == pass_max && strspn(pass, "0123456789abcdefABCDEF") == pass_max));
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (valid) {
        nvs_handle_t nvs;
        err = nvs_open(OPENGND_NVS_NAMESPACE, NVS_READWRITE, &nvs);
        if (err == ESP_OK) {
            err = nvs_set_str(nvs, OPENGND_NVS_KEY_WIFI_SSID, ssid);
            if (err == ESP_OK) err = nvs_set_str(nvs, OPENGND_NVS_KEY_WIFI_PASS, pass);
            if (err == ESP_OK) err = nvs_commit(nvs);
            nvs_close(nvs);
        }
    }
    cJSON_Delete(json);
    return err == ESP_OK;
}

static bool on_hil_action(const char *action_name, char *out_ui_state, size_t out_len, void *ctx)
{
    (void)ctx;
    if (!action_name) return false;
    if (strncmp(action_name, "B64_MCP:", 8U) == 0) {
        return convoai_local_talk_dispatch(action_name + 8U, out_ui_state, out_len);
    }

    const char lan_key_prefix[] = "LOCAL_INTERCOM_KEY:";
    if (strncmp(action_name, lan_key_prefix, sizeof(lan_key_prefix) - 1U) == 0) {
        bool ok = convoai_local_lan_provision_usb(action_name + sizeof(lan_key_prefix) - 1U);
        snprintf(out_ui_state, out_len, "{\"ok\":%s}", ok ? "true" : "false");
        return ok;
    }

    const char wifi_prefix[] = "WIFI_CONFIG:";
    if (strncmp(action_name, wifi_prefix, sizeof(wifi_prefix) - 1U) == 0) {
        bool ok = save_usb_wifi(action_name + sizeof(wifi_prefix) - 1U);
        snprintf(out_ui_state, out_len, "{\"ok\":%s}", ok ? "true" : "false");
        return ok;
    }

    const char cloud_prefix[] = "CLOUD_CONFIG:";
    if (strncmp(action_name, cloud_prefix, sizeof(cloud_prefix) - 1U) == 0) {
        cJSON *json = decode_usb_config(action_name + sizeof(cloud_prefix) - 1U);
        const char *token = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "device_token"));
        const char *base = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "cloud_base_url"));
        const char *expected_mac = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "device_mac"));
        char device_mac[18];
        convoai_format_device_mac_colon(device_mac, sizeof(device_mac));
        bool ok = token && base && expected_mac && strcmp(expected_mac, device_mac) == 0 &&
                  convoai_config_save_cloud_credentials(base, token);
        cJSON_Delete(json);
        snprintf(out_ui_state, out_len, "{\"ok\":%s}", ok ? "true" : "false");
        return ok;
    }

    if (strcmp(action_name, "SIM_LIVE") == 0) {
        convoai_cloud_hil_enter_live();
        s_ui_dirty = false;
        render_convoai_ui();
        snprintf(out_ui_state, out_len, "CONVOAI_LIVE");
        return true;
    }

    if (strcmp(action_name, "SIM_INTERCOM") == 0) {
        convoai_config_t cfg;
        convoai_config_get_snapshot(&cfg);
        convoai_cloud_hil_enter_intercom(
            ognd_i18n_pick5(cfg.ui_lang, "Daily Brief", "早间简报推送", "早間簡報推送", "朝のブリーフ", "아침 브리핑"),
            ognd_i18n_pick5(cfg.ui_lang,
                            "OpenGND ConvoAI Clock ready. Press to talk over cloud WebSocket. Rotate knob to scroll long notifications.",
                            "OpenGND 云端语音时钟已就绪。按一下开始对讲，转动顶部旋钮可滚动简报。",
                            "OpenGND 雲端語音時鐘已就緒。按一下開始對講，轉動頂部旋鈕可捲動簡報。",
                            "OpenGND 音声クロック準備完了。押して話してください。ノブ回転で長文スクロールが可能です。",
                            "OpenGND 음성 시계 준비 완료. 눌러서 대화하세요. 노브를 돌려 긴 알림을 스크롤하세요."));
        s_ui_dirty = false;
        render_convoai_ui();
        snprintf(out_ui_state, out_len, "CONVOAI_INTERCOM");
        return true;
    }

    int x0, y0, x1, y1;
    if (sscanf(action_name, "SIM_TASK_GESTURE:%d:%d:%d:%d", &x0, &y0, &x1, &y1) == 4) {
        if (convoai_tasks_open()) convoai_tasks_gesture(x0, y0, x1, y1);
        else if (x0 >= 114 && x0 < 306 && y0 >= 114 && y0 < 232) convoai_tasks_enter();
        render_convoai_ui();
        return true;
    }

    if (strcmp(action_name, "SIM_TALK") == 0) {
        start_selected_talk();
        render_convoai_ui();
        convoai_runtime_snapshot_t rt;
        convoai_cloud_get_snapshot(&rt);
        snprintf(out_ui_state, out_len, "%s", convoai_local_talk_view(NULL) != LOCAL_TALK_IDLE
                 ? "CONVOAI_LOCAL_TALK" : convoai_ui_state_str(rt.ui_state));
        return true;
    }

    if (strcmp(action_name, "SIM_IDLE") == 0) {
        if (convoai_local_talk_view(NULL) != LOCAL_TALK_IDLE) convoai_local_talk_cancel();
        convoai_cloud_hil_enter_idle();
        s_ui_dirty = false;
        render_convoai_ui();
        snprintf(out_ui_state, out_len, "CONVOAI_IDLE");
        return true;
    }

    if (strncmp(action_name, "SIM_SET_LANG:", 13) == 0) {
        const char *lstr = action_name + 13;
        ognd_lang_t nl = ognd_lang_from_str(lstr);
        convoai_config_set_lang(nl, lstr, true);
        (void)opengnd_fw_switcher_set_lang(nl, false);
        s_ui_dirty = false;
        render_convoai_ui();
        convoai_runtime_snapshot_t rt;
        convoai_cloud_get_snapshot(&rt);
        snprintf(out_ui_state, out_len, "%s",
                 s_settings_open ? "SETTINGS_MENU" : convoai_ui_state_str(rt.ui_state));
        return true;
    }

    if (strcmp(action_name, "SIM_OPEN_SETTINGS") == 0) {
        set_settings_open(true);
        s_ui_dirty = false;
        render_convoai_ui();
        snprintf(out_ui_state, out_len, "SETTINGS_MENU");
        return true;
    }

    if (strcmp(action_name, "SIM_CLOSE_SETTINGS") == 0) {
        set_settings_open(false);
        s_ui_dirty = false;
        render_convoai_ui();
        convoai_runtime_snapshot_t rt;
        convoai_cloud_get_snapshot(&rt);
        snprintf(out_ui_state, out_len, "%s", convoai_ui_state_str(rt.ui_state));
        return true;
    }

    if (strcmp(action_name, "SIM_MENU_NEXT") == 0) {
        settings_move(1);
        s_ui_dirty = false;
        render_convoai_ui();
        snprintf(out_ui_state, out_len, "SETTINGS_MENU");
        return true;
    }

    if (strcmp(action_name, "SIM_MENU_PREV") == 0) {
        settings_move(-1);
        s_ui_dirty = false;
        render_convoai_ui();
        snprintf(out_ui_state, out_len, "SETTINGS_MENU");
        return true;
    }

    if (strcmp(action_name, "SIM_MENU_SELECT") == 0) {
        settings_select(false);
        s_ui_dirty = false;
        render_convoai_ui();
        snprintf(out_ui_state, out_len, "SETTINGS_MENU");
        return true;
    }

    render_convoai_ui();
    convoai_runtime_snapshot_t rt;
    convoai_cloud_get_snapshot(&rt);
    snprintf(out_ui_state, out_len, "%s",
             s_settings_open ? "SETTINGS_MENU" : convoai_ui_state_str(rt.ui_state));
    return true;
}

/* -------------------------------------------------------------------------
 * Touch Handling (20ms Poll)
 * ------------------------------------------------------------------------- */
static touch_zone_t hit_test_zone(int x, int y, convoai_ui_state_t st,
                                  convoai_local_talk_phase_t local_phase)
{
    if (s_settings_open) {
        if (y >= 0 && y < SETTINGS_HEADER_HEIGHT && x >= SETTINGS_LEFT && x < 84) {
            return CTZ_SETTINGS_BACK;
        }
        if (s_settings_confirm) {
            if (y < 165 || y >= 212) return CTZ_NONE;
            if (x >= 16 && x < 152) return CTZ_SETTINGS_CANCEL;
            if (x >= 168 && x < 304) return CTZ_SETTINGS_CONFIRM_POWER;
            return CTZ_NONE;
        }

        if (x < SETTINGS_LEFT || x >= SETTINGS_RIGHT || y < SETTINGS_HEADER_HEIGHT) return CTZ_NONE;
        const int row = (y - SETTINGS_HEADER_HEIGHT) / SETTINGS_ROW_PITCH;
        if (row == SETTINGS_AUTO_BRIGHTNESS) return CTZ_SETTINGS_AUTO;
        if (row == SETTINGS_RECORDER) return CTZ_SETTINGS_RECORDER;
        if (row == SETTINGS_POWER) return CTZ_SETTINGS_POWER;
        if (row == SETTINGS_VOLUME || row == SETTINGS_BRIGHTNESS) {
            if (x >= SETTINGS_MINUS_X && x < SETTINGS_MINUS_X + SETTINGS_STEP_WIDTH) {
                return row == SETTINGS_VOLUME ? CTZ_SETTINGS_VOL_MINUS : CTZ_SETTINGS_BRIGHT_MINUS;
            }
            if (x >= SETTINGS_PLUS_X && x < SETTINGS_PLUS_X + SETTINGS_STEP_WIDTH) {
                return row == SETTINGS_VOLUME ? CTZ_SETTINGS_VOL_PLUS : CTZ_SETTINGS_BRIGHT_PLUS;
            }
        }
        return CTZ_NONE;
    }

    if (y >= 0 && y < CLOCK_HEADER_BOTTOM) {
        if (x >= CLOCK_SETTINGS_X && x < CLOCK_SETTINGS_X + CLOCK_TOP_BUTTON_W) return CTZ_SETTINGS_ICON;
        if (x >= CLOCK_MUTE_X && x < CLOCK_MUTE_X + CLOCK_TOP_BUTTON_W) return CTZ_MUTE_ICON;
        return CTZ_NONE;
    }

    if (local_phase != LOCAL_TALK_IDLE) {
        if (y < CLOCK_ACTION_Y || y >= CLOCK_ACTION_Y + CLOCK_ACTION_H) return CTZ_NONE;
        if (x >= CLOCK_AUX_X && x < CLOCK_AUX_X + CLOCK_AUX_W) return CTZ_LOCAL_CANCEL;
        if (local_phase == LOCAL_TALK_LISTENING && x >= CLOCK_TALK_X && x < CLOCK_TALK_X + CLOCK_TALK_W) {
            return CTZ_TALK;
        }
        return CTZ_NONE;
    }

    if ((st == CONVOAI_UI_IDLE || st == CONVOAI_UI_LIVE || st == CONVOAI_UI_CONNECTING)
        && y >= CLOCK_CONTENT_Y && y < 180 && x >= 8 && x < 102) {
        return CTZ_MASCOT_STAGE;
    }

    if (st == CONVOAI_UI_IDLE && x >= HOME_TASK_X && x < HOME_TASK_X + HOME_TASK_W && y >= HOME_TASK_Y && y < HOME_TASK_Y + HOME_TASK_H) return CTZ_TASK_LIST;
    if (y < CLOCK_ACTION_Y || y >= CLOCK_ACTION_Y + CLOCK_ACTION_H || x < 8 || x >= 312) {
        return CTZ_NONE;
    }
    if (st == CONVOAI_UI_IDLE || st == CONVOAI_UI_INTERCOM) {
        const int talk_x = st == CONVOAI_UI_IDLE ? CLOCK_HOME_TALK_X : CLOCK_TALK_X;
        if (x >= talk_x && x < talk_x + CLOCK_TALK_W) return CTZ_TALK;
        if (st == CONVOAI_UI_INTERCOM && x >= CLOCK_AUX_X && x < CLOCK_AUX_X + CLOCK_AUX_W) return CTZ_DISMISS;
        return CTZ_NONE;
    }
    if (st == CONVOAI_UI_CONNECTING) return CTZ_BTN_FULL;
    if (st == CONVOAI_UI_LIVE) {
        if (x < 154) return CTZ_BTN_LEFT;
        if (x >= 162) return CTZ_BTN_RIGHT;
    }
    return CTZ_NONE;
}

static void handle_settings_touch(touch_zone_t zone)
{
    if (zone == CTZ_SETTINGS_CANCEL || (zone == CTZ_SETTINGS_BACK && s_settings_confirm)) {
        s_settings_confirm = false;
    } else if (zone == CTZ_SETTINGS_BACK) {
        set_settings_open(false);
    } else if (zone == CTZ_SETTINGS_CONFIRM_POWER) {
        s_settings_power_selected = true;
        settings_select(true);
    } else {
        s_settings_editing = false;
        switch (zone) {
        case CTZ_SETTINGS_VOL_MINUS:
        case CTZ_SETTINGS_VOL_PLUS:
            s_settings_row = SETTINGS_VOLUME;
            settings_change(s_settings_row, zone == CTZ_SETTINGS_VOL_PLUS ? 1 : -1);
            break;
        case CTZ_SETTINGS_BRIGHT_MINUS:
        case CTZ_SETTINGS_BRIGHT_PLUS:
            s_settings_row = SETTINGS_BRIGHTNESS;
            settings_change(s_settings_row, zone == CTZ_SETTINGS_BRIGHT_PLUS ? 1 : -1);
            break;
        case CTZ_SETTINGS_AUTO:
            s_settings_row = SETTINGS_AUTO_BRIGHTNESS;
            settings_change(s_settings_row, 0);
            break;
        case CTZ_SETTINGS_RECORDER:
            s_settings_row = SETTINGS_RECORDER;
            settings_select(false);
            break;
        case CTZ_SETTINGS_POWER:
            s_settings_row = SETTINGS_POWER;
            settings_select(false);
            break;
        default:
            break;
        }
    }
    mark_ui_dirty();
}

static void handle_touch_tick_20ms(void)
{
    if (!convoai_touch_is_ready()) return;
    int tx = 0;
    int ty = 0;
    bool down = false;
    (void)convoai_touch_poll(&tx, &ty, &down);

    static bool task_pressed = false;
    static unsigned task_releases;
    static int first_x, first_y, last_x, last_y;
    if (!s_settings_open && convoai_tasks_open()) {
        convoai_runtime_snapshot_t task_runtime;
        convoai_cloud_get_snapshot(&task_runtime);
        if (task_runtime.ui_state == CONVOAI_UI_IDLE && convoai_local_talk_view(NULL) == LOCAL_TALK_IDLE) {
            if (down) {
                task_releases = 0;
                if (!task_pressed) {
                    first_x = tx;
                    first_y = ty;
                }
                last_x = tx;
                last_y = ty;
                task_pressed = true;
            } else if (task_pressed && ++task_releases >= 3) {
                task_releases = 0;
                task_pressed = false;
                convoai_tasks_gesture(first_x, first_y, last_x, last_y);
            }
            return;
        }
    }
    task_pressed = false;
    if (down) {
        s_release_streak = 0U;
        if (s_touch_was_down) return;
    } else {
        if (!s_touch_was_down || ++s_release_streak < 3U) return;
        s_release_streak = 0U;
    }
    s_touch_was_down = down;

    convoai_runtime_snapshot_t rt;
    convoai_cloud_get_snapshot(&rt);
    const convoai_local_talk_phase_t local_phase = convoai_local_talk_view(NULL);
    touch_zone_t zone = hit_test_zone(tx, ty, rt.ui_state, local_phase);
    if (down) {
        s_pressed_zone = zone;
        s_pressed_ui_state = rt.ui_state;
        return;
    }

    touch_zone_t pressed = s_pressed_zone;
    s_pressed_zone = CTZ_NONE;
    if (pressed == CTZ_NONE || zone != pressed) return;
    if (s_pressed_ui_state != rt.ui_state && pressed != CTZ_TALK
        && pressed != CTZ_SETTINGS_ICON && pressed != CTZ_MUTE_ICON && !s_settings_open) return;

    if (s_settings_open) {
        handle_settings_touch(pressed);
    } else if (pressed == CTZ_SETTINGS_ICON) {
        set_settings_open(true);
    } else if (pressed == CTZ_MUTE_ICON) {
        bool next_muted = convoai_config_toggle_muted();
        convoai_config_t cfg;
        convoai_config_get_snapshot(&cfg);
        convoai_audio_set_output_config(cfg.volume, next_muted);
        s_ui_dirty = true;
    } else if (pressed == CTZ_MASCOT_STAGE) {
        s_pet_happy_until_us = esp_timer_get_time() + 1800000LL;
        s_ui_dirty = true;
    } else if (pressed == CTZ_TASK_LIST) {
        convoai_tasks_enter();
    } else if (pressed == CTZ_TALK) {
        if (local_phase == LOCAL_TALK_LISTENING) convoai_local_talk_toggle();
        else start_selected_talk();
    } else if (pressed == CTZ_LOCAL_CANCEL) {
        convoai_local_talk_cancel();
    } else if (pressed == CTZ_DISMISS) {
        convoai_cloud_dismiss_intercom();
    } else if (rt.ui_state == CONVOAI_UI_CONNECTING) {
        if (pressed == CTZ_BTN_FULL) {
            convoai_cloud_stop_session();
        }
    } else if (rt.ui_state == CONVOAI_UI_LIVE) {
        if (pressed == CTZ_BTN_LEFT) {
            convoai_audio_set_mic_muted(!convoai_audio_is_mic_muted());
            s_ui_dirty = true;
        } else if (pressed == CTZ_BTN_RIGHT) {
            convoai_cloud_stop_session();
        }
    }
}

static void handle_home_input(const opengnd_fw_input_events_t *ev, convoai_config_t *cfg)
{
    if (!ev->encoder_delta && !ev->knob_short && !ev->return_short) return;
    if ((ev->knob_short || ev->return_short) && convoai_alarm_dismiss()) {
        s_ui_dirty = true;
        return;
    }
    convoai_local_talk_phase_t local_phase = convoai_local_talk_view(NULL);
    if (local_phase != LOCAL_TALK_IDLE) {
        if (ev->return_short) convoai_local_talk_cancel();
        else if (ev->knob_short && local_phase == LOCAL_TALK_LISTENING) convoai_local_talk_toggle();
        return;
    }

    if (convoai_tasks_open()) {
        convoai_runtime_snapshot_t rt;
        convoai_cloud_get_snapshot(&rt);
        if (rt.ui_state == CONVOAI_UI_IDLE) {
            if (ev->return_short) convoai_tasks_back();
            else if (ev->encoder_delta) convoai_tasks_scroll(ev->encoder_delta);
            return;
        }
    }

    if (ev->encoder_delta != 0) {
        convoai_runtime_snapshot_t rt;
        convoai_cloud_get_snapshot(&rt);
        if (rt.ui_state == CONVOAI_UI_LIVE) {
            uint8_t nvol = convoai_config_adjust_volume(ev->encoder_delta);
            convoai_config_get_snapshot(cfg);
            convoai_audio_set_output_config(nvol, cfg->muted);
            s_vol_nvs_dirty = true;
            s_settings_changed_us = esp_timer_get_time();
            s_ui_dirty = true;
        } else if (rt.ui_state == CONVOAI_UI_INTERCOM) {
            convoai_cloud_scroll_intercom(ev->encoder_delta);
        }
    }

    if (ev->knob_short) {
        convoai_runtime_snapshot_t rt;
        convoai_cloud_get_snapshot(&rt);
        if (rt.ui_state == CONVOAI_UI_LIVE || rt.ui_state == CONVOAI_UI_CONNECTING) {
            convoai_cloud_stop_session();
        } else {
            start_selected_talk();
        }
    }

    if (ev->return_short) {
        convoai_runtime_snapshot_t rt;
        convoai_cloud_get_snapshot(&rt);
        if (rt.ui_state == CONVOAI_UI_LIVE || rt.ui_state == CONVOAI_UI_CONNECTING) {
            convoai_cloud_stop_session();
        } else if (rt.ui_state == CONVOAI_UI_INTERCOM) {
            convoai_cloud_dismiss_intercom();
        } else {
            convoai_config_get_snapshot(cfg);
            bool next_muted = convoai_config_toggle_muted();
            convoai_audio_set_output_config(cfg->volume, next_muted);
            s_ui_dirty = true;
        }
    }
}

/* -------------------------------------------------------------------------
 * Main Entrypoint (`app_main`)
 * ------------------------------------------------------------------------- */
void app_main(void)
{
    /* 0. Early Boot Rescue Window (`SW3 KEY_Return` IO48, BEFORE Wi-Fi/SPI) */
    if (opengnd_early_boot_rescue_check() == OPENGND_RESCUE_SAFE_WEBOTA) {
        ESP_ERROR_CHECK(opengnd_webota_enter_safe_mode("convoai-safe-mode", CONVOAI_FW_VERSION));
        return;
    }

    ESP_LOGI(TAG, "Booting %s · OpenGND ConvoAI Clock v%s", BOARD_MODEL_NAME, CONVOAI_FW_VERSION);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    convoai_config_init_and_load();
    convoai_storage_init();
    ESP_ERROR_CHECK(opengnd_skin_runtime_init(NULL));

    start_network();
    convoai_local_lan_init();

    const opengnd_webota_config_t ota_cfg = {
        .fw_variant = CONVOAI_FW_VARIANT,
        .fw_version = CONVOAI_FW_VERSION,
        .mdns_hostname = BOARD_DEFAULT_MDNS_HOSTNAME,
        .http_port = 80,
        .on_config_save = NULL,
    };
    ESP_ERROR_CHECK(opengnd_webota_start(&ota_cfg));
    ESP_ERROR_CHECK(convoai_http_register(opengnd_webota_get_httpd_handle(), mark_ui_dirty));

    init_controls_and_adc();

    const opengnd_lcd_hil_config_t hil_cfg = {
        .fw_variant = CONVOAI_FW_VARIANT,
        .fw_version = CONVOAI_FW_VERSION,
        .skip_direct_env_read = false,
        .shared_adc1_handle = s_adc1_handle,
        .on_action = on_hil_action,
        .action_user_ctx = NULL,
        .usb_only_mcp = true,
    };
    ESP_ERROR_CHECK(opengnd_lcd_hil_init(&hil_cfg));
    init_backlight_pwm();
    ESP_ERROR_CHECK(opengnd_lcd_hil_register_httpd(opengnd_webota_get_httpd_handle()));

    /* Init Touch & Audio AFTER IO9 reset & I2C1 setup */
    (void)convoai_touch_init();
    (void)convoai_audio_init();
    convoai_local_talk_init(mark_ui_dirty);
    convoai_tasks_init(mark_ui_dirty);

    convoai_config_t cfg;
    convoai_config_get_snapshot(&cfg);
    convoai_audio_set_output_config(cfg.volume, cfg.muted);
    apply_backlight_brightness(convoai_config_effective_brightness(&cfg));

    convoai_cloud_init(mark_ui_dirty);
    if (!s_is_ap) {
        convoai_cloud_notify_network_ready(true);
    }

    const opengnd_fw_switcher_config_t sw_cfg = {
        .fw_variant = CONVOAI_FW_VARIANT,
        .fw_version = CONVOAI_FW_VERSION,
        .mark_dirty = mark_ui_dirty,
        .app_manages_settings = true,
        .on_lang_changed = sw_on_lang_changed,
    };
    ESP_ERROR_CHECK(opengnd_fw_switcher_init(&sw_cfg));
    (void)opengnd_fw_switcher_set_lang(cfg.ui_lang, false);
    opengnd_fw_switcher_set_network(s_active_ssid, s_active_ip, s_is_ap);

    poll_power_and_light_2s();
    opengnd_webota_mark_app_valid();

    s_ui_dirty = false;
    render_convoai_ui();

    uint32_t sub_ticks_5ms = 0U;
    int last_minute = -1;

    for (;;) {
        opengnd_fw_input_events_t ev = {0};
        opengnd_fw_switcher_poll_5ms(&ev);

        if (ev.settings_toggled) {
            set_settings_open(!s_settings_open);
        } else if (s_settings_open) {
            settings_move(ev.encoder_delta);
            if (ev.knob_short) settings_select(true);
            if (ev.return_short) settings_back();
        } else {
            handle_home_input(&ev, &cfg);
        }

        if ((sub_ticks_5ms % 4U) == 0U) {
            handle_touch_tick_20ms();
        }

        sub_ticks_5ms++;

        /* 100ms: Debounced settings persistence and animation refresh. */
        if ((sub_ticks_5ms % 20U) == 0U) {
            convoai_local_talk_tick();
            if (!s_settings_open && convoai_local_talk_view(NULL) == LOCAL_TALK_LISTENING) mark_ui_dirty();
            if ((s_vol_nvs_dirty || s_display_nvs_dirty)
                && (esp_timer_get_time() - s_settings_changed_us) >= 1200000LL) {
                flush_settings();
            }
            convoai_runtime_snapshot_t rt;
            convoai_cloud_get_snapshot(&rt);
            if (!s_settings_open && !rt.hil_locked
                && (rt.ui_state == CONVOAI_UI_LIVE || rt.ui_state == CONVOAI_UI_CONNECTING)) {
                s_anim_phase++;
                s_ui_dirty = true;
            }
        }

        /* 500ms: Idle mascot blink ticker */
        if ((sub_ticks_5ms % 100U) == 0U) {
            convoai_runtime_snapshot_t rt;
            convoai_cloud_get_snapshot(&rt);
            if (!s_settings_open && !rt.hil_locked && rt.ui_state == CONVOAI_UI_IDLE) {
                s_anim_phase++;
                if ((s_anim_phase % 9U) <= 1U) {
                    s_ui_dirty = true;
                }
            }
        }

        /* 1.0s: Cloud 1Hz heartbeat/WS ping + Wall clock minute & alarm/timer refresh */
        if ((sub_ticks_5ms % 200U) == 0U) {
            convoai_cloud_tick_1hz();
            if (convoai_alarm_tick_1s() || convoai_rec_is_active()) {
                s_ui_dirty = true;
            }
            convoai_runtime_snapshot_t rt;
            convoai_cloud_get_snapshot(&rt);
            if (rt.ui_state == CONVOAI_UI_LIVE && !rt.hil_locked) {
                s_ui_dirty = true;
            }
            time_t now = time(NULL);
            struct tm lt = {0};
            localtime_r(&now, &lt);
            int cur_min = (lt.tm_year >= 120) ? (lt.tm_hour * 60 + lt.tm_min) : -2;
            if (cur_min != last_minute) {
                last_minute = cur_min;
                s_ui_dirty = true;
            }
        }

        /* 2.0s: Battery UVLO + Light ADC + Env refresh */
        if ((sub_ticks_5ms % 400U) == 0U) {
            poll_power_and_light_2s();
            s_ui_dirty = true;
        }

        if (s_ui_dirty) {
            convoai_config_get_snapshot(&cfg);
            apply_backlight_brightness(convoai_config_effective_brightness(&cfg));
            s_ui_dirty = false;
            render_convoai_ui();
        }

        vTaskDelay(pdMS_TO_TICKS(5));
    }
}
