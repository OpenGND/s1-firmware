/**
 * @file opengnd_fw_switcher.c
 * @brief OpenGND SKU-01 Unified Physical Controls, Dual-OTA Fast Swap &
 *        Wi-Fi Cloud Self-OTA Firmware Switcher Implementation (`v1.3.0`)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "opengnd_fw_switcher.h"
#include "opengnd_board_power.h"
#include "opengnd_lcd_hil.h"
#include "opengnd_utf8_font.h"
#include "board_pins.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "ognd_switcher";

/* Official OpenGND Hardware Screen Dark Palette (RGB565 LE) */
#define SW_COL_BG               0x0841U /* #090A0C */
#define SW_COL_SURFACE          0x1082U /* #101216 */
#define SW_COL_ELEVATED         0x10C4U /* #161920 */
#define SW_COL_BORDER           0x2126U /* #232730 */
#define SW_COL_ORANGE           0xFA80U /* #FF5500 */
#define SW_COL_DARK_ORANGE      0x38A0U /* #381400 */
#define SW_COL_GREEN            0x15D0U /* #10B981 */
#define SW_COL_AMBER            0xFCC1U /* #F59E0B */
#define SW_COL_RED              0xEA28U /* #EF4444 */
#define SW_COL_DARK_RED         0x5041U /* #500A0A */
#define SW_COL_TEXT             0xF7BEU /* #F4F5F7 */
#define SW_COL_MUTED            0x8C94U /* #8B93A1 */

#define SW_LCD_W                320
#define SW_LCD_H                240

#define SW_RELEASE_GATE_MS      150U
#define SW_SHORT_MIN_MS         35U
#define SW_SHORT_MAX_MS         1200U

#define SW_OTA_STACK_BYTES      8192U
#define SW_OTA_RX_BUF_BYTES     4096U
#define SW_MAX_BODY_BYTES       1024U
#define SW_HTTP_MAX_REDIRECTS   5

typedef struct {
    const char *variant;
    const char *title;
    const char *menu_label;
    const char *menu_label_zh_cn;
    const char *menu_label_zh_tw;
    const char *path;
} fw_catalog_entry_t;

static const fw_catalog_entry_t s_catalog[] = {
    {
        .variant          = "agent-hud",
        .title            = "AgentHUD Co-Pilot",
        .menu_label       = "CLOUD -> AGENT-HUD CO-PILOT",
        .menu_label_zh_cn = "云切 -> AgentHUD AI 助手",
        .menu_label_zh_tw = "雲切 -> AgentHUD AI 助手",
        .path             = "/firmware/opengnd-clock-agent-hud.bin",
    },
    {
        .variant          = "convoai-clock",
        .title            = "Agora Live AI Clock",
        .menu_label       = "CLOUD -> AGORA LIVE AI CLOCK",
        .menu_label_zh_cn = "云切 -> 声网实时角色钟",
        .menu_label_zh_tw = "雲切 -> 聲網即時角色鐘",
        .path             = "/firmware/opengnd-clock-convoai.bin",
    },
    {
        .variant          = "voxdeck-macro",
        .title            = "VoxDeck Voice & Macro",
        .menu_label       = "CLOUD -> VOXDECK VOICE & MACRO",
        .menu_label_zh_cn = "云切 -> VoxDeck 语音宏",
        .menu_label_zh_tw = "雲切 -> VoxDeck 語音巨集",
        .path             = "/firmware/opengnd-clock-voxdeck.bin",
    },
    {
        .variant          = "offline-recorder",
        .title            = "PocketNote Recorder",
        .menu_label       = "CLOUD -> POCKETNOTE RECORDER",
        .menu_label_zh_cn = "云切 -> PocketNote 录音本",
        .menu_label_zh_tw = "雲切 -> PocketNote 錄音本",
        .path             = "/firmware/opengnd-clock-recorder.bin",
    },
    {
        .variant          = "geek-dashboard",
        .title            = "FlipTicker & Homelab",
        .menu_label       = "CLOUD -> FLIPTICKER & HOMELAB",
        .menu_label_zh_cn = "云切 -> FlipTicker 极客看板",
        .menu_label_zh_tw = "雲切 -> FlipTicker 極客看板",
        .path             = "/firmware/opengnd-clock-ticker.bin",
    },
    {
        .variant          = "byok-ai-clock",
        .title            = "Daily AI Clock",
        .menu_label       = "CLOUD -> DAILY AI CLOCK",
        .menu_label_zh_cn = "云切 -> BYOK 日常闹钟",
        .menu_label_zh_tw = "雲切 -> BYOK 日常鬧鐘",
        .path             = "/firmware/opengnd-clock-byok.bin",
    },
    {
        .variant          = "clock-ai-kvm",
        .title            = "Clock AI-KVM (USB)",
        .menu_label       = "CLOUD -> CLOCK AI-KVM (USB)",
        .menu_label_zh_cn = "云切 -> Clock AI-KVM",
        .menu_label_zh_tw = "雲切 -> Clock AI-KVM",
        .path             = "/firmware/opengnd-clock-ai-kvm.bin",
    },
    {
        .variant          = "webota-recovery",
        .title            = "Unlock Bridge",
        .menu_label       = "CLOUD -> UNLOCK BRIDGE",
        .menu_label_zh_cn = "云切 -> Unlock 引导桥",
        .menu_label_zh_tw = "雲切 -> Unlock 引導橋",
        .path             = "/firmware/opengnd-clock-unlock-bridge.bin",
    },
};

#define SW_CATALOG_COUNT    ((int)(sizeof(s_catalog) / sizeof(s_catalog[0])))
#define SW_TOTAL_ITEMS      (1 + SW_CATALOG_COUNT + 3)

typedef struct {
    bool     pressed;
    uint32_t held_ms;
    bool     chord_seen;
} btn_track_t;

/* Internal DRAM stack for PSRAM/Cache-safe OTA flash writes */
static DRAM_ATTR StackType_t s_ota_stack[SW_OTA_STACK_BYTES / sizeof(StackType_t)];
static DRAM_ATTR StaticTask_t s_ota_tcb;

static SemaphoreHandle_t s_lock = NULL;
static bool s_initialized = false;
static opengnd_fw_switcher_config_t s_cfg = {0};
static char s_fw_variant[32] = "sku01-fw";
static char s_fw_version[24] = "1.3.0";
static ognd_lang_t s_ui_lang = OGND_LANG_EN;

/* Network status */
static char s_net_ssid[64] = "";
static char s_net_ip[40] = "192.168.4.1";
static bool s_net_is_ap = true;

/* Menu & Slot state */
static bool s_menu_open = false;
static int s_selected_idx = 0;
static char s_running_part[20] = "ota_0";
static char s_other_part[20] = "ota_1";
static bool s_other_valid = false;
static char s_other_label[48] = "[SLOT EMPTY]";
static char s_other_project[36] = "";
static char s_other_version[36] = "";

/* Cloud Pull state */
static opengnd_pull_state_t s_pull_state = OPENGND_PULL_IDLE;
static int s_pull_progress = 0;
static uint32_t s_pull_received_kb = 0;
static uint32_t s_pull_total_kb = 0;
static char s_pull_target[32] = "";
static char s_pull_url_override[256] = "";
static char s_pull_error[96] = "";

/* Scanner state */
static bool s_gate_passed = false;
static uint32_t s_gate_release_ms = 0;
static int64_t s_last_poll_us = 0;
static int s_prev_enc_a = 1;
static btn_track_t s_btn_knob = {0};
static btn_track_t s_btn_ret = {0};
static btn_track_t s_btn_set = {0};

static void ensure_lock(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
}

static void lock_sw(void)
{
    ensure_lock();
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock_sw(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void notify_dirty(void)
{
    if (s_cfg.mark_dirty) {
        s_cfg.mark_dirty();
    }
}

static void set_cors_headers(httpd_req_t *req)
{
    if (!req) {
        return;
    }
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
}

static void nvs_read_ota_base_url(char *out_buf, size_t out_len)
{
    if (!out_buf || out_len == 0U) {
        return;
    }
    out_buf[0] = '\0';
    nvs_handle_t h = 0;
    if (nvs_open(OPENGND_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = out_len;
    if (nvs_get_str(h, OPENGND_NVS_KEY_OTA_BASE_URL, out_buf, &len) != ESP_OK) {
        out_buf[0] = '\0';
    }
    nvs_close(h);
}

static const char *friendly_project_name(const char *project_name)
{
    if (!project_name || !project_name[0]) {
        return "UNKNOWN";
    }
    if (strcmp(project_name, "opengnd_agent_hud_clock") == 0) {
        return "AGENT-HUD";
    }
    if (strcmp(project_name, "opengnd_convoai_clock") == 0) {
        return "AGORA CLOCK";
    }
    if (strcmp(project_name, "opengnd_byok_ai_clock") == 0) {
        return "DAILY CLOCK";
    }
    if (strcmp(project_name, "opengnd_clock_ai_kvm") == 0) {
        return "CLOCK AI-KVM";
    }
    if (strcmp(project_name, "opengnd_webota_recovery") == 0) {
        return "UNLOCK BRIDGE";
    }
    if (strcmp(project_name, "opengnd_geek_dashboard") == 0) {
        return "GEEK DASH";
    }
    return project_name;
}

static const fw_catalog_entry_t *find_catalog_entry(const char *variant_id)
{
    if (!variant_id || !variant_id[0]) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(s_catalog) / sizeof(s_catalog[0]); ++i) {
        if (strcmp(s_catalog[i].variant, variant_id) == 0) {
            return &s_catalog[i];
        }
    }
    return NULL;
}

static void refresh_slot_metadata_locked(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);

    if (running && running->label[0]) {
        snprintf(s_running_part, sizeof(s_running_part), "%s", running->label);
    } else {
        snprintf(s_running_part, sizeof(s_running_part), "unknown");
    }

    if (other && other->label[0]) {
        snprintf(s_other_part, sizeof(s_other_part), "%s", other->label);
    } else {
        snprintf(s_other_part, sizeof(s_other_part), "none");
    }

    s_other_valid = false;
    snprintf(s_other_label, sizeof(s_other_label), "[SLOT EMPTY]");
    s_other_project[0] = '\0';
    s_other_version[0] = '\0';

    if (other && other != running) {
        esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
        esp_err_t st_err = esp_ota_get_state_partition(other, &st);
        bool slot_bad = (st_err == ESP_OK) &&
                        (st == ESP_OTA_IMG_INVALID || st == ESP_OTA_IMG_ABORTED);
        esp_app_desc_t desc;
        if (!slot_bad && esp_ota_get_partition_description(other, &desc) == ESP_OK) {
            s_other_valid = true;
            snprintf(s_other_project, sizeof(s_other_project), "%s", desc.project_name);
            snprintf(s_other_version, sizeof(s_other_version), "%s", desc.version);
            snprintf(s_other_label, sizeof(s_other_label), "%.18s v%.10s",
                     friendly_project_name(desc.project_name), desc.version);
        }
    }
}

static void configure_input_pin_non_destructive(int pin)
{
    if (pin == BOARD_PIN_NC) {
        return;
    }
    const gpio_num_t g = (gpio_num_t)pin;
    gpio_set_direction(g, GPIO_MODE_INPUT);
    gpio_pullup_en(g);
    gpio_pulldown_dis(g);
}

static inline bool read_btn_pressed(int pin)
{
    if (pin == BOARD_PIN_NC) {
        return false;
    }
    return gpio_get_level((gpio_num_t)pin) == BOARD_BTN_ACTIVE_LEVEL;
}

/* -------------------------------------------------------------------------
 * 1. Initialization & Network Sync
 * ------------------------------------------------------------------------- */
esp_err_t opengnd_fw_switcher_init(const opengnd_fw_switcher_config_t *cfg)
{
    lock_sw();
    if (cfg) {
        s_cfg = *cfg;
        if (cfg->fw_variant && cfg->fw_variant[0]) {
            snprintf(s_fw_variant, sizeof(s_fw_variant), "%s", cfg->fw_variant);
        }
        if (cfg->fw_version && cfg->fw_version[0]) {
            snprintf(s_fw_version, sizeof(s_fw_version), "%s", cfg->fw_version);
        }
    }

    configure_input_pin_non_destructive(BOARD_ENC_BTN_PIN);
    configure_input_pin_non_destructive(BOARD_BTN_PIN_RETURN);
    configure_input_pin_non_destructive(BOARD_BTN_PIN_SETTINGS);
    configure_input_pin_non_destructive(BOARD_ENC_PIN_A);
    configure_input_pin_non_destructive(BOARD_ENC_PIN_B);

    if (BOARD_ENC_PIN_A != BOARD_PIN_NC) {
        s_prev_enc_a = gpio_get_level((gpio_num_t)BOARD_ENC_PIN_A);
    }

    s_gate_passed = false;
    s_gate_release_ms = 0;
    s_last_poll_us = esp_timer_get_time();
    memset(&s_btn_knob, 0, sizeof(s_btn_knob));
    memset(&s_btn_ret, 0, sizeof(s_btn_ret));
    memset(&s_btn_set, 0, sizeof(s_btn_set));

    refresh_slot_metadata_locked();
    s_ui_lang = ognd_i18n_load_nvs();
    s_initialized = true;
    unlock_sw();

    opengnd_lcd_hil_set_extra_str("ui_lang", ognd_lang_to_str(s_ui_lang));
    ESP_LOGI(TAG, "Firmware switcher ready (%s v%s, lang=%s, running=%s, other=%s [%s])",
             s_fw_variant, s_fw_version, ognd_lang_to_str(s_ui_lang),
             s_running_part, s_other_part, s_other_label);
    return ESP_OK;
}

ognd_lang_t opengnd_fw_switcher_get_lang(void)
{
    lock_sw();
    ognd_lang_t lang = s_ui_lang;
    unlock_sw();
    return lang;
}

esp_err_t opengnd_fw_switcher_set_lang(ognd_lang_t lang, bool persist_nvs)
{
    if (lang != OGND_LANG_EN &&
        lang != OGND_LANG_ZH_CN &&
        lang != OGND_LANG_ZH_TW &&
        lang != OGND_LANG_JA &&
        lang != OGND_LANG_KO) {
        lang = OGND_LANG_EN;
    }

    esp_err_t err = ESP_OK;
    if (persist_nvs) {
        err = ognd_i18n_save_nvs(lang);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Save ui_lang to NVS failed: %s", esp_err_to_name(err));
        }
    }

    lock_sw();
    s_ui_lang = lang;
    void (*on_changed)(ognd_lang_t) = s_cfg.on_lang_changed;
    void (*dirty_cb)(void) = s_cfg.mark_dirty;
    unlock_sw();

    opengnd_lcd_hil_set_extra_str("ui_lang", ognd_lang_to_str(lang));
    if (on_changed) {
        on_changed(lang);
    }
    if (dirty_cb) {
        dirty_cb();
    }
    return err;
}

void opengnd_fw_switcher_set_network(const char *ssid, const char *ip, bool is_ap)
{
    lock_sw();
    bool changed = (s_net_is_ap != is_ap);
    if (ssid) {
        if (strcmp(s_net_ssid, ssid) != 0) {
            changed = true;
        }
        snprintf(s_net_ssid, sizeof(s_net_ssid), "%s", ssid);
    }
    if (ip && ip[0]) {
        if (strcmp(s_net_ip, ip) != 0) {
            changed = true;
        }
        snprintf(s_net_ip, sizeof(s_net_ip), "%s", ip);
    }
    s_net_is_ap = is_ap;
    bool open_now = s_menu_open;
    unlock_sw();

    if (changed && open_now) {
        notify_dirty();
    }
}

/* -------------------------------------------------------------------------
 * 2. Unified 5ms Button & Encoder Scanner
 * ------------------------------------------------------------------------- */
static void update_btn_track(btn_track_t *b, bool cur_pressed, int active_count,
                             uint32_t dt_ms, bool *out_short_release)
{
    *out_short_release = false;

    if (!b->pressed && cur_pressed) {
        b->pressed = true;
        b->held_ms = 0U;
        b->chord_seen = (active_count >= 2);
    } else if (b->pressed && cur_pressed) {
        if (b->held_ms < 60000U) {
            b->held_ms += dt_ms;
        }
        if (active_count >= 2) {
            b->chord_seen = true;
        }
    } else if (b->pressed && !cur_pressed) {
        if (!b->chord_seen &&
            b->held_ms >= SW_SHORT_MIN_MS &&
            b->held_ms <= SW_SHORT_MAX_MS) {
            *out_short_release = true;
        }
        b->pressed = false;
        b->held_ms = 0U;
        b->chord_seen = false;
    }
}

void opengnd_fw_switcher_poll_5ms(opengnd_fw_input_events_t *out_events)
{
    opengnd_fw_input_events_t ev = {0};
    if (!s_initialized) {
        if (out_events) {
            *out_events = ev;
        }
        return;
    }

    int64_t now_us = esp_timer_get_time();
    uint32_t dt_ms = 5U;
    if (s_last_poll_us > 0 && now_us > s_last_poll_us) {
        int64_t diff_ms = (now_us - s_last_poll_us) / 1000LL;
        if (diff_ms < 1LL) {
            diff_ms = 1LL;
        } else if (diff_ms > 100LL) {
            diff_ms = 100LL;
        }
        dt_ms = (uint32_t)diff_ms;
    }
    s_last_poll_us = now_us;

    bool k_knob = read_btn_pressed(BOARD_ENC_BTN_PIN);
    bool k_ret  = read_btn_pressed(BOARD_BTN_PIN_RETURN);
    bool k_set  = read_btn_pressed(BOARD_BTN_PIN_SETTINGS);

    if (!s_gate_passed) {
        if (!k_knob && !k_ret && !k_set) {
            s_gate_release_ms += dt_ms;
            if (s_gate_release_ms >= SW_RELEASE_GATE_MS) {
                s_gate_passed = true;
                if (BOARD_ENC_PIN_A != BOARD_PIN_NC) {
                    s_prev_enc_a = gpio_get_level((gpio_num_t)BOARD_ENC_PIN_A);
                }
            }
        } else {
            s_gate_release_ms = 0U;
        }
        if (out_events) {
            *out_events = ev;
        }
        return;
    }

    int active_count = (k_knob ? 1 : 0) + (k_ret ? 1 : 0) + (k_set ? 1 : 0);
    bool knob_falling = (!s_btn_knob.pressed && k_knob);

    if (knob_falling && !opengnd_fw_switcher_is_open() && s_cfg.on_knob_falling_closed) {
        s_cfg.on_knob_falling_closed();
    }

    bool knob_short = false;
    bool ret_short = false;
    bool set_short = false;

    update_btn_track(&s_btn_knob, k_knob, active_count, dt_ms, &knob_short);
    update_btn_track(&s_btn_ret, k_ret, active_count, dt_ms, &ret_short);
    update_btn_track(&s_btn_set, k_set, active_count, dt_ms, &set_short);

    int enc_delta = 0;
    if (BOARD_ENC_PIN_A != BOARD_PIN_NC && BOARD_ENC_PIN_B != BOARD_PIN_NC) {
        int cur_a = gpio_get_level((gpio_num_t)BOARD_ENC_PIN_A);
        if (s_prev_enc_a == 1 && cur_a == 0) {
            int cur_b = gpio_get_level((gpio_num_t)BOARD_ENC_PIN_B);
            enc_delta = (cur_b == 1) ? 1 : -1;
        }
        s_prev_enc_a = cur_a;
    }

    if (s_cfg.app_manages_settings) {
        ev.settings_toggled = set_short;
        ev.encoder_delta = enc_delta;
        ev.knob_short = knob_short;
        ev.return_short = ret_short;
    } else if (set_short) {
        opengnd_fw_switcher_open(!opengnd_fw_switcher_is_open());
        ev.settings_toggled = true;
    } else if (opengnd_fw_switcher_is_open()) {
        if (ret_short) {
            opengnd_fw_switcher_open(false);
            ev.settings_toggled = true;
        } else {
            if (enc_delta != 0) {
                opengnd_fw_switcher_menu_move(enc_delta);
            }
            if (knob_short) {
                (void)opengnd_fw_switcher_activate_selected();
            }
        }
    } else {
        ev.encoder_delta = enc_delta;
        ev.knob_short = knob_short;
        ev.return_short = ret_short;
    }

    if (out_events) {
        *out_events = ev;
    }
}

/* -------------------------------------------------------------------------
 * 3. Menu State Control
 * ------------------------------------------------------------------------- */
bool opengnd_fw_switcher_is_open(void)
{
    lock_sw();
    bool open = s_menu_open;
    unlock_sw();
    return open;
}

void opengnd_fw_switcher_open(bool open)
{
    bool changed = false;
    lock_sw();
    if (s_menu_open != open) {
        s_menu_open = open;
        changed = true;
    }
    if (open && s_pull_state != OPENGND_PULL_DOWNLOADING &&
        s_pull_state != OPENGND_PULL_VERIFYING &&
        s_pull_state != OPENGND_PULL_REBOOTING) {
        refresh_slot_metadata_locked();
        if (s_pull_state == OPENGND_PULL_ERROR) {
            s_pull_state = OPENGND_PULL_IDLE;
            s_pull_error[0] = '\0';
        }
    }
    unlock_sw();

    if (changed) {
        if (s_cfg.on_menu_toggled) {
            s_cfg.on_menu_toggled(open);
        }
        notify_dirty();
    }
}

void opengnd_fw_switcher_menu_move(int delta)
{
    if (delta == 0) {
        return;
    }
    lock_sw();
    int n = SW_TOTAL_ITEMS;
    int next = (s_selected_idx + delta) % n;
    if (next < 0) {
        next += n;
    }
    s_selected_idx = next;
    unlock_sw();
    notify_dirty();
}

/* -------------------------------------------------------------------------
 * 4. Dual-OTA Swap & Cloud Pull Worker
 * ------------------------------------------------------------------------- */
static void async_swap_task(void *arg)
{
    const esp_partition_t *target = (const esp_partition_t *)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_err_t err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition(%s) failed: %s",
                 target->label, esp_err_to_name(err));
        lock_sw();
        s_pull_state = OPENGND_PULL_ERROR;
        snprintf(s_pull_error, sizeof(s_pull_error), "Swap failed: %s", esp_err_to_name(err));
        unlock_sw();
        notify_dirty();
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGW(TAG, "Dual-OTA fast swap -> '%s', soft rebooting...", target->label);
    opengnd_power_soft_reboot();
}

esp_err_t opengnd_fw_switcher_swap_other_slot(void)
{
    lock_sw();
    if (s_pull_state == OPENGND_PULL_DOWNLOADING ||
        s_pull_state == OPENGND_PULL_VERIFYING ||
        s_pull_state == OPENGND_PULL_REBOOTING) {
        unlock_sw();
        return ESP_ERR_INVALID_STATE;
    }

    refresh_slot_metadata_locked();
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    bool valid = s_other_valid && other && other != running;
    if (!valid) {
        s_pull_state = OPENGND_PULL_ERROR;
        snprintf(s_pull_error, sizeof(s_pull_error), "Opposite OTA slot is empty");
        unlock_sw();
        notify_dirty();
        return ESP_ERR_NOT_FOUND;
    }

    s_pull_state = OPENGND_PULL_REBOOTING;
    s_pull_progress = 100;
    snprintf(s_pull_target, sizeof(s_pull_target), "%s", other->label);
    s_pull_error[0] = '\0';
    unlock_sw();

    notify_dirty();

    TaskHandle_t h = xTaskCreateStaticPinnedToCore(
        async_swap_task,
        "ognd_ota_swap",
        SW_OTA_STACK_BYTES / sizeof(StackType_t),
        (void *)other,
        4,
        s_ota_stack,
        &s_ota_tcb,
        0);
    if (!h) {
        esp_err_t err = esp_ota_set_boot_partition(other);
        if (err == ESP_OK) {
            opengnd_power_soft_reboot();
        }
        return err;
    }
    return ESP_OK;
}

static bool try_pull_single_url(const char *url,
                                uint8_t *rx_buf,
                                const esp_partition_t *update_part,
                                char *out_err,
                                size_t out_err_len,
                                bool *out_flash_started)
{
    *out_flash_started = false;
    out_err[0] = '\0';

    ESP_LOGI(TAG, "Cloud OTA pull attempt -> %s", url);

    esp_http_client_config_t http_cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 15000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .max_redirection_count = SW_HTTP_MAX_REDIRECTS,
    };

    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (!client) {
        snprintf(out_err, out_err_len, "HTTP client init failed");
        return false;
    }

    esp_err_t err = ESP_FAIL;
    int status = 0;
    int64_t content_len = -1;
    int redirects = 0;

    while (redirects <= SW_HTTP_MAX_REDIRECTS) {
        err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            snprintf(out_err, out_err_len, "Connect err: %s", esp_err_to_name(err));
            esp_http_client_cleanup(client);
            return false;
        }
        content_len = esp_http_client_fetch_headers(client);
        status = esp_http_client_get_status_code(client);
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            esp_http_client_flush_response(client, NULL);
            esp_http_client_close(client);
            if (esp_http_client_set_redirection(client) != ESP_OK) {
                snprintf(out_err, out_err_len, "Redirect failed");
                esp_http_client_cleanup(client);
                return false;
            }
            redirects++;
            continue;
        }
        break;
    }

    if (status != 200) {
        snprintf(out_err, out_err_len, "HTTP %d", status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    if (content_len > 0 && (size_t)content_len > update_part->size) {
        snprintf(out_err, out_err_len, "Image > slot (%lldB)", (long long)content_len);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    /* Read at least sizeof(esp_image_header_t) bytes before touching Flash */
    size_t first_len = 0;
    bool eof_in_hdr = false;
    while (first_len < sizeof(esp_image_header_t)) {
        int r = esp_http_client_read(client, (char *)(rx_buf + first_len),
                                     (int)(SW_OTA_RX_BUF_BYTES - first_len));
        if (r == -ESP_ERR_HTTP_EAGAIN) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (r < 0) {
            snprintf(out_err, out_err_len, "Header read err");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }
        if (r == 0) {
            eof_in_hdr = true;
            break;
        }
        first_len += (size_t)r;
    }

    if (eof_in_hdr || first_len < sizeof(esp_image_header_t)) {
        snprintf(out_err, out_err_len, "Truncated header (%uB)", (unsigned)first_len);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    const esp_image_header_t *hdr = (const esp_image_header_t *)rx_buf;
    if (hdr->magic != ESP_IMAGE_HEADER_MAGIC) {
        snprintf(out_err, out_err_len, "Bad magic 0x%02X (need 0xE9)", (unsigned)hdr->magic);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    if (hdr->chip_id != 0x0009U) {
        snprintf(out_err, out_err_len, "Wrong chip 0x%04X (need S3)", (unsigned)hdr->chip_id);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    esp_ota_handle_t ota_handle = 0;
    err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        snprintf(out_err, out_err_len, "ota_begin: %s", esp_err_to_name(err));
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    *out_flash_started = true;

    uint32_t total_kb = (content_len > 0) ? (uint32_t)((content_len + 1023LL) / 1024LL) : 0U;
    lock_sw();
    s_pull_total_kb = total_kb;
    s_pull_received_kb = 0;
    s_pull_progress = 0;
    unlock_sw();
    notify_dirty();

    size_t written = 0;
    uint32_t chunk_cnt = 0;
    int last_pct = -1;
    uint32_t last_kb_ui = 0;

    err = esp_ota_write(ota_handle, rx_buf, first_len);
    if (err != ESP_OK) {
        snprintf(out_err, out_err_len, "ota_write: %s", esp_err_to_name(err));
        esp_ota_abort(ota_handle);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    written += first_len;
    chunk_cnt++;

    bool stream_ok = true;
    for (;;) {
        int r = esp_http_client_read(client, (char *)rx_buf, SW_OTA_RX_BUF_BYTES);
        if (r == -ESP_ERR_HTTP_EAGAIN) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (r < 0) {
            snprintf(out_err, out_err_len, "Stream read error");
            stream_ok = false;
            break;
        }
        if (r == 0) {
            bool chunked = esp_http_client_is_chunked_response(client);
            if ((chunked || content_len >= 0) && !esp_http_client_is_complete_data_received(client)) {
                snprintf(out_err, out_err_len, "Truncated download");
                stream_ok = false;
            }
            break;
        }

        if (written + (size_t)r > update_part->size) {
            snprintf(out_err, out_err_len, "Exceeds slot capacity");
            stream_ok = false;
            break;
        }

        err = esp_ota_write(ota_handle, rx_buf, (size_t)r);
        if (err != ESP_OK) {
            snprintf(out_err, out_err_len, "Flash write err: %s", esp_err_to_name(err));
            stream_ok = false;
            break;
        }

        written += (size_t)r;
        chunk_cnt++;

        uint32_t cur_kb = (uint32_t)(written / 1024U);
        int cur_pct = 0;
        if (content_len > 0) {
            cur_pct = (int)((written * 100ULL) / (uint64_t)content_len);
            if (cur_pct > 100) {
                cur_pct = 100;
            }
        } else {
            cur_pct = (int)((cur_kb * 100U) / 2048U);
            if (cur_pct > 99) {
                cur_pct = 99;
            }
        }

        if ((chunk_cnt & 3U) == 0U) {
            vTaskDelay(pdMS_TO_TICKS(2));
        }

        bool ui_step = (last_pct < 0) ||
                       (cur_pct - last_pct >= 4) ||
                       (cur_pct == 100 && last_pct != 100) ||
                       (content_len <= 0 && (cur_kb - last_kb_ui >= 64U));
        if (ui_step) {
            last_pct = cur_pct;
            last_kb_ui = cur_kb;
            lock_sw();
            s_pull_progress = cur_pct;
            s_pull_received_kb = cur_kb;
            unlock_sw();
            notify_dirty();
            vTaskDelay(pdMS_TO_TICKS(8));
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (!stream_ok || written < sizeof(esp_image_header_t)) {
        esp_ota_abort(ota_handle);
        return false;
    }

    lock_sw();
    s_pull_state = OPENGND_PULL_VERIFYING;
    s_pull_progress = 100;
    s_pull_received_kb = (uint32_t)(written / 1024U);
    unlock_sw();
    notify_dirty();
    vTaskDelay(pdMS_TO_TICKS(20));

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        snprintf(out_err, out_err_len, "Verify err: %s", esp_err_to_name(err));
        return false;
    }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        snprintf(out_err, out_err_len, "Set boot err: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "Cloud OTA verified (%u B -> '%s'). Rebooting...",
             (unsigned)written, update_part->label);
    return true;
}

static void cloud_pull_task(void *arg)
{
    (void)arg;

    uint8_t *rx_buf = (uint8_t *)heap_caps_malloc(SW_OTA_RX_BUF_BYTES,
                                                  MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!rx_buf) {
        lock_sw();
        s_pull_state = OPENGND_PULL_ERROR;
        snprintf(s_pull_error, sizeof(s_pull_error), "No internal DRAM RX buffer");
        unlock_sw();
        notify_dirty();
        vTaskDelete(NULL);
        return;
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part || update_part == running) {
        heap_caps_free(rx_buf);
        lock_sw();
        s_pull_state = OPENGND_PULL_ERROR;
        snprintf(s_pull_error, sizeof(s_pull_error), "No inactive OTA slot");
        unlock_sw();
        notify_dirty();
        vTaskDelete(NULL);
        return;
    }

    char target_variant[32];
    char custom_url[256];
    lock_sw();
    snprintf(target_variant, sizeof(target_variant), "%s", s_pull_target);
    snprintf(custom_url, sizeof(custom_url), "%s", s_pull_url_override);
    unlock_sw();

    char urls[2][320];
    int url_count = 0;

    if (custom_url[0] != '\0') {
        snprintf(urls[url_count++], sizeof(urls[0]), "%s", custom_url);
    } else {
        const fw_catalog_entry_t *cat = find_catalog_entry(target_variant);
        if (!cat) {
            heap_caps_free(rx_buf);
            lock_sw();
            s_pull_state = OPENGND_PULL_ERROR;
            snprintf(s_pull_error, sizeof(s_pull_error), "Unknown firmware variant");
            unlock_sw();
            notify_dirty();
            vTaskDelete(NULL);
            return;
        }

        char base_url[192] = {0};
        nvs_read_ota_base_url(base_url, sizeof(base_url));
        size_t blen = strlen(base_url);
        while (blen > 0U && base_url[blen - 1U] == '/') {
            base_url[--blen] = '\0';
        }

        if (blen > 0U) {
            snprintf(urls[url_count++], sizeof(urls[0]), "%s%s", base_url, cat->path);
        } else {
            snprintf(urls[url_count++], sizeof(urls[0]), "%s%s",
                     OPENGND_FW_SWITCHER_DEFAULT_URL, cat->path);
            snprintf(urls[url_count++], sizeof(urls[0]), "%s%s",
                     OPENGND_FW_SWITCHER_FALLBACK_URL, cat->path);
        }
    }

    char err_buf[96] = "Download failed";
    bool ok = false;
    for (int i = 0; i < url_count; ++i) {
        bool flash_started = false;
        ok = try_pull_single_url(urls[i], rx_buf, update_part, err_buf, sizeof(err_buf), &flash_started);
        if (ok || flash_started) {
            break;
        }
        ESP_LOGW(TAG, "Attempt %d/%d failed (%s): %s", i + 1, url_count, urls[i], err_buf);
    }

    heap_caps_free(rx_buf);

    if (ok) {
        lock_sw();
        s_pull_state = OPENGND_PULL_REBOOTING;
        s_pull_progress = 100;
        s_pull_error[0] = '\0';
        unlock_sw();
        notify_dirty();
        vTaskDelay(pdMS_TO_TICKS(900));
        opengnd_power_soft_reboot();
    }

    lock_sw();
    s_pull_state = OPENGND_PULL_ERROR;
    snprintf(s_pull_error, sizeof(s_pull_error), "%s", err_buf);
    unlock_sw();
    notify_dirty();
    vTaskDelete(NULL);
}

esp_err_t opengnd_fw_switcher_start_cloud_pull(const char *variant_id, const char *optional_url)
{
    const bool has_url = (optional_url && optional_url[0] != '\0');
    const fw_catalog_entry_t *cat = find_catalog_entry(variant_id);
    if (!cat && !has_url) {
        return ESP_ERR_INVALID_ARG;
    }

    lock_sw();
    if (s_pull_state == OPENGND_PULL_DOWNLOADING ||
        s_pull_state == OPENGND_PULL_VERIFYING ||
        s_pull_state == OPENGND_PULL_REBOOTING) {
        unlock_sw();
        return ESP_ERR_INVALID_STATE;
    }

    if (s_net_is_ap && !has_url) {
        s_pull_state = OPENGND_PULL_ERROR;
        snprintf(s_pull_error, sizeof(s_pull_error), "NEED STA WIFI -> http://192.168.4.1");
        unlock_sw();
        notify_dirty();
        return ESP_ERR_NOT_ALLOWED;
    }

    s_pull_state = OPENGND_PULL_DOWNLOADING;
    s_pull_progress = 0;
    s_pull_received_kb = 0;
    s_pull_total_kb = 0;
    s_pull_error[0] = '\0';
    snprintf(s_pull_target, sizeof(s_pull_target), "%s",
             cat ? cat->variant : (variant_id ? variant_id : "custom"));
    snprintf(s_pull_url_override, sizeof(s_pull_url_override), "%s",
             has_url ? optional_url : "");
    unlock_sw();
    notify_dirty();

    TaskHandle_t h = xTaskCreateStaticPinnedToCore(
        cloud_pull_task,
        "ognd_ota_pull",
        SW_OTA_STACK_BYTES / sizeof(StackType_t),
        NULL,
        4,
        s_ota_stack,
        &s_ota_tcb,
        0);
    if (!h) {
        lock_sw();
        s_pull_state = OPENGND_PULL_ERROR;
        snprintf(s_pull_error, sizeof(s_pull_error), "Failed to spawn OTA task");
        unlock_sw();
        notify_dirty();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t opengnd_fw_switcher_activate_selected(void)
{
    lock_sw();
    int idx = s_selected_idx;
    bool busy = (s_pull_state == OPENGND_PULL_DOWNLOADING ||
                 s_pull_state == OPENGND_PULL_VERIFYING ||
                 s_pull_state == OPENGND_PULL_REBOOTING);
    unlock_sw();

    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }

    if (idx == 0) {
        return opengnd_fw_switcher_swap_other_slot();
    }
    if (idx >= 1 && idx <= SW_CATALOG_COUNT) {
        return opengnd_fw_switcher_start_cloud_pull(s_catalog[idx - 1].variant, NULL);
    }
    if (idx == SW_CATALOG_COUNT + 1) {
        opengnd_reboot_to_usb_download();
        return ESP_OK;
    }
    if (idx == SW_CATALOG_COUNT + 2) {
        opengnd_power_soft_reboot();
        return ESP_OK;
    }
    if (idx == SW_CATALOG_COUNT + 3) {
        opengnd_power_shutdown();
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

/* -------------------------------------------------------------------------
 * 5. Status Snapshot & Dark-Locked 320x240 SETTINGS_MENU Renderer
 * ------------------------------------------------------------------------- */
void opengnd_fw_switcher_get_status(opengnd_fw_switcher_status_t *out_status)
{
    if (!out_status) {
        return;
    }
    lock_sw();
    memset(out_status, 0, sizeof(*out_status));
    out_status->menu_open = s_menu_open;
    out_status->selected_index = s_selected_idx;
    out_status->is_ap = s_net_is_ap;
    snprintf(out_status->ip, sizeof(out_status->ip), "%s", s_net_ip);
    snprintf(out_status->running_partition, sizeof(out_status->running_partition), "%s", s_running_part);
    snprintf(out_status->other_partition, sizeof(out_status->other_partition), "%s", s_other_part);
    out_status->other_valid = s_other_valid;
    snprintf(out_status->other_label, sizeof(out_status->other_label), "%s", s_other_label);
    out_status->pull_state = s_pull_state;
    out_status->pull_progress = s_pull_progress;
    out_status->pull_received_kb = s_pull_received_kb;
    out_status->pull_total_kb = s_pull_total_kb;
    snprintf(out_status->pull_target, sizeof(out_status->pull_target), "%s", s_pull_target);
    snprintf(out_status->pull_error, sizeof(out_status->pull_error), "%s", s_pull_error);
    unlock_sw();
}

static void sw_draw_utf8_or_ascii(uint16_t *fb_be,
                                    int x,
                                    int y_utf8,
                                    int y_ascii,
                                    int max_w,
                                    uint16_t col_le,
                                    ognd_lang_t lang,
                                    const char *txt_utf8,
                                    const char *txt_ascii)
{
    (void)lang;
    if (fb_be != NULL && txt_utf8 && txt_utf8[0] != '\0') {
        opengnd_utf8_draw_line(fb_be, SW_LCD_W, SW_LCD_H, x, y_utf8, max_w, col_le, txt_utf8);
    } else if (s_cfg.draw_text && txt_ascii) {
        s_cfg.draw_text(x, y_ascii, 1, col_le, txt_ascii);
    }
}

static void sw_draw_status_line(uint16_t *fb_be,
                                  int x,
                                  int y_16,
                                  int y_12,
                                  int y_5x7,
                                  int max_w,
                                  uint16_t col_le,
                                  ognd_lang_t lang,
                                  const char *txt_utf8,
                                  const char *txt_ascii)
{
    if (fb_be != NULL) {
        if (lang == OGND_LANG_EN && txt_ascii && txt_ascii[0] != '\0') {
            opengnd_utf8_draw_line_12px(fb_be, SW_LCD_W, SW_LCD_H, x, y_12, max_w, col_le, txt_ascii);
            return;
        }
        if (txt_utf8 && txt_utf8[0] != '\0') {
            opengnd_utf8_draw_line(fb_be, SW_LCD_W, SW_LCD_H, x, y_16, max_w, col_le, txt_utf8);
            return;
        }
    }
    if (s_cfg.draw_text && txt_ascii) {
        s_cfg.draw_text(x, y_5x7, 1, col_le, txt_ascii);
    }
}

void opengnd_fw_switcher_render_menu(void)
{
    if (!s_cfg.fill_rect || !s_cfg.rect_border || !s_cfg.draw_text) {
        return;
    }

    opengnd_fw_switcher_status_t st;
    opengnd_fw_switcher_get_status(&st);
    ognd_lang_t lang = opengnd_fw_switcher_get_lang();
    uint16_t *fb_be = opengnd_lcd_hil_get_fb();

    char hdr_fw[48];
    char hdr_sub[96];
    char row0_en[64];
    char row0_cn[64];
    char row0_tw[64];
    char st_line[96];
    char st_line_i18n[96];
    char ver_line[16];

    /* Background */
    s_cfg.fill_rect(0, 0, SW_LCD_W, SW_LCD_H, SW_COL_BG);

    /* Header (y=0..34) */
    s_cfg.fill_rect(0, 0, SW_LCD_W, 34, SW_COL_SURFACE);
    s_cfg.rect_border(0, 0, SW_LCD_W, 34, 1, SW_COL_BORDER);
    s_cfg.fill_rect(0, 0, 4, 34, SW_COL_ORANGE);
    if (fb_be != NULL) {
        opengnd_utf8_draw_line(fb_be, SW_LCD_W, SW_LCD_H, 10, 3, 100, SW_COL_ORANGE,
                               ognd_i18n_pick(lang, "SETTINGS", "系统设置", "系統設定"));
    } else {
        s_cfg.draw_text(10, 6, 2, SW_COL_ORANGE, "SETTINGS");
    }

    snprintf(hdr_fw, sizeof(hdr_fw), "FW:%.15s v%.8s", s_fw_variant, s_fw_version);
    if (fb_be != NULL) {
        opengnd_utf8_draw_line_12px(fb_be, SW_LCD_W, SW_LCD_H, 114, 6, 200, SW_COL_TEXT, hdr_fw);
    } else {
        s_cfg.draw_text(114, 9, 1, SW_COL_TEXT, hdr_fw);
    }

    if (st.is_ap) {
        snprintf(hdr_sub, sizeof(hdr_sub), "SLOT:%-6.15s | AP:%.39s", st.running_partition, st.ip);
        if (fb_be != NULL) {
            opengnd_utf8_draw_line_12px(fb_be, SW_LCD_W, SW_LCD_H, 10, 20, 302, SW_COL_AMBER, hdr_sub);
        } else {
            s_cfg.draw_text(10, 22, 1, SW_COL_AMBER, hdr_sub);
        }
    } else {
        snprintf(hdr_sub, sizeof(hdr_sub), "SLOT:%-6.15s | STA:%.39s", st.running_partition, st.ip);
        if (fb_be != NULL) {
            opengnd_utf8_draw_line_12px(fb_be, SW_LCD_W, SW_LCD_H, 10, 20, 302, SW_COL_GREEN, hdr_sub);
        } else {
            s_cfg.draw_text(10, 22, 1, SW_COL_GREEN, hdr_sub);
        }
    }

    /* Dynamic Menu Items (1 Fast Swap + SW_CATALOG_COUNT Cloud + 3 Power) via 8-row scrolling viewport (y=38..196, 18px height, 20px stride) */
    snprintf(row0_en, sizeof(row0_en), "FAST SWAP: %.34s",
             st.other_valid ? st.other_label : "[SLOT EMPTY]");
    snprintf(row0_cn, sizeof(row0_cn), "双槽秒切: %.24s",
             st.other_valid ? st.other_label : "[空槽位]");
    snprintf(row0_tw, sizeof(row0_tw), "雙槽秒切: %.24s",
             st.other_valid ? st.other_label : "[空槽位]");

    const char *items_en[SW_TOTAL_ITEMS];
    const char *items_cn[SW_TOTAL_ITEMS];
    const char *items_tw[SW_TOTAL_ITEMS];
    items_en[0] = row0_en;
    items_cn[0] = row0_cn;
    items_tw[0] = row0_tw;
    for (int i = 0; i < SW_CATALOG_COUNT; ++i) {
        items_en[1 + i] = s_catalog[i].menu_label;
        items_cn[1 + i] = s_catalog[i].menu_label_zh_cn;
        items_tw[1 + i] = s_catalog[i].menu_label_zh_tw;
    }
    items_en[1 + SW_CATALOG_COUNT + 0] = "TYPE-C USB DOWNLOAD MODE";
    items_en[1 + SW_CATALOG_COUNT + 1] = "SOFT REBOOT DEVICE";
    items_en[1 + SW_CATALOG_COUNT + 2] = "POWER OFF (0V CUT BAT)";
    items_cn[1 + SW_CATALOG_COUNT + 0] = "Type-C USB 下载模式";
    items_cn[1 + SW_CATALOG_COUNT + 1] = "软重启设备";
    items_cn[1 + SW_CATALOG_COUNT + 2] = "关机 (0V 切断电池)";
    items_tw[1 + SW_CATALOG_COUNT + 0] = "Type-C USB 下載模式";
    items_tw[1 + SW_CATALOG_COUNT + 1] = "軟重啟設備";
    items_tw[1 + SW_CATALOG_COUNT + 2] = "關機 (0V 切斷電池)";

    int selected = st.selected_index;
    if (selected < 0) {
        selected = 0;
    }
    if (selected >= SW_TOTAL_ITEMS) {
        selected = SW_TOTAL_ITEMS - 1;
    }
    int view_start = (selected >= OPENGND_FW_SWITCHER_MENU_ROWS)
                         ? (selected - (OPENGND_FW_SWITCHER_MENU_ROWS - 1))
                         : 0;
    if (view_start < 0) {
        view_start = 0;
    }
    if (view_start > SW_TOTAL_ITEMS - OPENGND_FW_SWITCHER_MENU_ROWS) {
        view_start = SW_TOTAL_ITEMS - OPENGND_FW_SWITCHER_MENU_ROWS;
    }

    for (int slot = 0; slot < OPENGND_FW_SWITCHER_MENU_ROWS; ++slot) {
        int item_idx = view_start + slot;
        int ry = 38 + slot * 20;
        bool sel = (item_idx == selected);
        if (sel) {
            s_cfg.fill_rect(6, ry, 308, 18, SW_COL_DARK_ORANGE);
            s_cfg.rect_border(6, ry, 308, 18, 1, SW_COL_ORANGE);
            s_cfg.fill_rect(6, ry, 3, 18, SW_COL_ORANGE);
            if (fb_be != NULL) {
                opengnd_utf8_draw_line(fb_be, SW_LCD_W, SW_LCD_H, 11, ry + 1, 10, SW_COL_ORANGE, ">");
            } else {
                s_cfg.draw_text(12, ry + 5, 1, SW_COL_ORANGE, ">");
            }
        } else {
            s_cfg.fill_rect(6, ry, 308, 18, SW_COL_SURFACE);
            s_cfg.rect_border(6, ry, 308, 18, 1, SW_COL_BORDER);
        }

        uint16_t txt_col = SW_COL_TEXT;
        if (item_idx == 0) {
            txt_col = st.other_valid ? SW_COL_GREEN : (sel ? SW_COL_AMBER : SW_COL_MUTED);
        } else if (item_idx == SW_TOTAL_ITEMS - 1) {
            txt_col = SW_COL_RED;
        }
        sw_draw_utf8_or_ascii(fb_be, 22, ry + 1, ry + 5, 288, txt_col, lang,
                              ognd_i18n_pick(lang, items_en[item_idx], items_cn[item_idx], items_tw[item_idx]),
                              items_en[item_idx]);
    }

    /* Status / Progress Bar (x=6, y=200, w=308, h=22) */
    if (st.pull_state == OPENGND_PULL_DOWNLOADING ||
        st.pull_state == OPENGND_PULL_VERIFYING ||
        st.pull_state == OPENGND_PULL_REBOOTING) {
        uint16_t bar_col = (st.pull_state == OPENGND_PULL_REBOOTING) ? SW_COL_GREEN : SW_COL_ORANGE;
        s_cfg.fill_rect(6, 200, 308, 22, SW_COL_SURFACE);
        s_cfg.rect_border(6, 200, 308, 22, 1, bar_col);

        if (st.pull_state == OPENGND_PULL_REBOOTING) {
            snprintf(st_line, sizeof(st_line), "100%% REBOOTING INTO NEW FW...");
        } else if (st.pull_state == OPENGND_PULL_VERIFYING) {
            snprintf(st_line, sizeof(st_line), "VERIFYING %.16s (%luKB)...",
                     st.pull_target, (unsigned long)st.pull_received_kb);
        } else if (st.pull_total_kb > 0U) {
            snprintf(st_line, sizeof(st_line), "DL %.14s %3d%% (%lu/%luKB)",
                     st.pull_target, st.pull_progress,
                     (unsigned long)st.pull_received_kb,
                     (unsigned long)st.pull_total_kb);
        } else {
            snprintf(st_line, sizeof(st_line), "DL %.14s %3d%% (%luKB)",
                     st.pull_target, st.pull_progress,
                     (unsigned long)st.pull_received_kb);
        }
        if (fb_be != NULL) {
            opengnd_utf8_draw_line_12px(fb_be, SW_LCD_W, SW_LCD_H, 12, 201, 296, bar_col, st_line);
        } else {
            s_cfg.draw_text(12, 203, 1, bar_col, st_line);
        }

        s_cfg.fill_rect(12, 213, 296, 6, SW_COL_BG);
        int pct = st.pull_progress;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        int fill_w = (296 * pct) / 100;
        if (fill_w > 0) {
            s_cfg.fill_rect(12, 213, fill_w, 6, bar_col);
        }
    } else if (st.pull_state == OPENGND_PULL_ERROR) {
        if (strcmp(st.pull_error, "NEED STA WIFI -> http://192.168.4.1") == 0) {
            s_cfg.fill_rect(6, 200, 308, 22, SW_COL_SURFACE);
            s_cfg.rect_border(6, 200, 308, 22, 1, SW_COL_AMBER);
            sw_draw_status_line(
                fb_be, 12, 203, 205, 207, 296, SW_COL_AMBER, lang,
                ognd_i18n_pick(lang, "NEED STA WIFI -> http://192.168.4.1",
                               "需先联网 -> http://192.168.4.1",
                               "需先聯網 -> http://192.168.4.1"),
                "NEED STA WIFI -> http://192.168.4.1");
        } else {
            s_cfg.fill_rect(6, 200, 308, 22, SW_COL_DARK_RED);
            s_cfg.rect_border(6, 200, 308, 22, 1, SW_COL_RED);
            snprintf(st_line, sizeof(st_line), "ERR: %.42s", st.pull_error);
            snprintf(st_line_i18n, sizeof(st_line_i18n), "%s %.28s",
                     ognd_i18n_pick(lang, "ERR:", "错误:", "錯誤:"), st.pull_error);
            sw_draw_status_line(fb_be, 12, 203, 205, 207, 296, SW_COL_RED, lang, st_line_i18n, st_line);
        }
    } else if (st.is_ap) {
        s_cfg.fill_rect(6, 200, 308, 22, SW_COL_SURFACE);
        if (selected >= 1 && selected <= SW_CATALOG_COUNT) {
            s_cfg.rect_border(6, 200, 308, 22, 1, SW_COL_AMBER);
            sw_draw_status_line(
                fb_be, 12, 203, 205, 207, 296, SW_COL_AMBER, lang,
                ognd_i18n_pick(lang, "CLOUD PULL: WIFI OR USB FLASH",
                               "云切需联网 (或用电脑 USB 刷入)",
                               "雲切需聯網 (或用電腦 USB 刷入)"),
                "CLOUD PULL: WIFI OR USB FLASH");
        } else {
            s_cfg.rect_border(6, 200, 308, 22, 1, SW_COL_GREEN);
            sw_draw_status_line(
                fb_be, 12, 203, 205, 207, 296, SW_COL_GREEN, lang,
                ognd_i18n_pick(lang, "LOCAL / USB READY | SELECT ACTION",
                               "本机 / USB 就绪 | 请选择操作",
                               "本機 / USB 就緒 | 請選擇操作"),
                "LOCAL / USB READY | SELECT ACTION");
        }
    } else {
        s_cfg.fill_rect(6, 200, 308, 22, SW_COL_SURFACE);
        s_cfg.rect_border(6, 200, 308, 22, 1, SW_COL_GREEN);
        snprintf(st_line, sizeof(st_line), "WIFI OK (%.24s) | SELECT ACTION", st.ip);
        snprintf(st_line_i18n, sizeof(st_line_i18n), "%s (%.20s)",
                 ognd_i18n_pick(lang, "WIFI OK", "已联网 | 请选择操作", "已聯網 | 請選擇操作"),
                 st.ip);
        sw_draw_status_line(fb_be, 12, 203, 205, 207, 296, SW_COL_GREEN, lang, st_line_i18n, st_line);
    }

    /* Footer (y=224..239) */
    if (fb_be != NULL && lang == OGND_LANG_EN) {
        opengnd_utf8_draw_line_12px(fb_be, SW_LCD_W, SW_LCD_H, 10, 226, 122, SW_COL_ORANGE, "[KNOB] MOVE/OK");
        opengnd_utf8_draw_line_12px(fb_be, SW_LCD_W, SW_LCD_H, 136, 226, 130, SW_COL_MUTED, "[SW3/SW4] BACK");
    } else if (fb_be != NULL) {
        opengnd_utf8_draw_line(fb_be, SW_LCD_W, SW_LCD_H, 10, 224, 130, SW_COL_ORANGE,
                               ognd_i18n_pick(lang, "[KNOB] MOVE/OK", "[旋钮]选择/确认", "[旋鈕]選擇/確認"));
        opengnd_utf8_draw_line(fb_be, SW_LCD_W, SW_LCD_H, 146, 224, 120, SW_COL_MUTED,
                               ognd_i18n_pick(lang, "[SW3/SW4] BACK", "[SW3/4]返回", "[SW3/4]返回"));
    } else {
        s_cfg.draw_text(10, 226, 1, SW_COL_ORANGE, "[KNOB] MOVE/OK");
        s_cfg.draw_text(136, 226, 1, SW_COL_MUTED, "[SW3/SW4] BACK");
    }
    snprintf(ver_line, sizeof(ver_line), "v%.8s", s_fw_version);
    if (fb_be != NULL) {
        opengnd_utf8_draw_line_12px(fb_be, SW_LCD_W, SW_LCD_H, 274, 226, 42, SW_COL_MUTED, ver_line);
    } else {
        s_cfg.draw_text(274, 226, 1, SW_COL_MUTED, ver_line);
    }

    if (s_cfg.flush) {
        s_cfg.flush();
    }
}

/* -------------------------------------------------------------------------
 * 6. CORS REST HTTP Endpoints (`/api/system/ota-slots`, `ota-swap`, `ota-pull`)
 * ------------------------------------------------------------------------- */
static const char *pull_state_str(opengnd_pull_state_t st)
{
    switch (st) {
        case OPENGND_PULL_DOWNLOADING: return "downloading";
        case OPENGND_PULL_VERIFYING:   return "verifying";
        case OPENGND_PULL_REBOOTING:   return "rebooting";
        case OPENGND_PULL_ERROR:       return "error";
        case OPENGND_PULL_IDLE:
        default:                       return "idle";
    }
}

static esp_err_t send_json_resp(httpd_req_t *req, const char *status, cJSON *root)
{
    set_cors_headers(req);
    if (status) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    char *out = root ? cJSON_PrintUnformatted(root) : NULL;
    if (root) {
        cJSON_Delete(root);
    }
    if (!out) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"OOM\"}", HTTPD_RESP_USE_STRLEN);
    }
    esp_err_t res = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    cJSON_free(out);
    return res;
}

static esp_err_t send_json_err(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        set_cors_headers(req);
        httpd_resp_set_status(req, status);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
    }
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg ? msg : "Request error");
    return send_json_resp(req, status, root);
}

static esp_err_t ota_options_handler(httpd_req_t *req)
{
    set_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t ota_slots_get_handler(httpd_req_t *req)
{
    const esp_app_desc_t *run_desc = esp_app_get_description();
    char ota_base_url[192] = {0};
    nvs_read_ota_base_url(ota_base_url, sizeof(ota_base_url));

    lock_sw();
    if (s_pull_state == OPENGND_PULL_IDLE || s_pull_state == OPENGND_PULL_ERROR) {
        refresh_slot_metadata_locked();
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        unlock_sw();
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }

    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "running_partition", s_running_part);
    cJSON_AddStringToObject(root, "running_variant", s_fw_variant);
    cJSON_AddStringToObject(root, "running_project", run_desc ? run_desc->project_name : "");
    cJSON_AddStringToObject(root, "running_version", s_fw_version);
    cJSON_AddStringToObject(root, "ui_lang", ognd_lang_to_str(s_ui_lang));
    cJSON_AddStringToObject(root, "lang", ognd_lang_to_str(s_ui_lang));
    cJSON_AddStringToObject(root, "other_partition", s_other_part);
    cJSON_AddBoolToObject(root, "other_valid", s_other_valid);
    cJSON_AddStringToObject(root, "other_label", s_other_label);
    cJSON_AddStringToObject(root, "other_project", s_other_project);
    cJSON_AddStringToObject(root, "other_version", s_other_version);
    cJSON_AddStringToObject(root, "ota_base_url", ota_base_url);
    cJSON_AddBoolToObject(root, "is_ap", s_net_is_ap);
    cJSON_AddStringToObject(root, "pull_state", pull_state_str(s_pull_state));
    cJSON_AddNumberToObject(root, "pull_progress", (double)s_pull_progress);
    cJSON_AddNumberToObject(root, "pull_received_kb", (double)s_pull_received_kb);
    cJSON_AddNumberToObject(root, "pull_total_kb", (double)s_pull_total_kb);
    cJSON_AddStringToObject(root, "pull_target", s_pull_target);
    cJSON_AddStringToObject(root, "pull_error", s_pull_error);
    unlock_sw();

    cJSON *cat_arr = cJSON_CreateArray();
    if (cat_arr) {
        for (size_t i = 0; i < sizeof(s_catalog) / sizeof(s_catalog[0]); ++i) {
            cJSON *item = cJSON_CreateObject();
            if (!item) {
                continue;
            }
            cJSON_AddStringToObject(item, "variant", s_catalog[i].variant);
            cJSON_AddStringToObject(item, "title", s_catalog[i].title);
            cJSON_AddStringToObject(item, "path", s_catalog[i].path);
            cJSON_AddItemToArray(cat_arr, item);
        }
        cJSON_AddItemToObject(root, "catalog", cat_arr);
    }

    return send_json_resp(req, "200 OK", root);
}

static esp_err_t ota_swap_post_handler(httpd_req_t *req)
{
    esp_err_t err = opengnd_fw_switcher_swap_other_slot();
    if (err == ESP_ERR_INVALID_STATE) {
        return send_json_err(req, "409 Conflict", "OTA operation already in progress");
    }
    if (err == ESP_ERR_NOT_FOUND) {
        return send_json_err(req, "404 Not Found", "Opposite OTA slot is empty or invalid");
    }
    if (err != ESP_OK) {
        return send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    opengnd_fw_switcher_status_t st;
    opengnd_fw_switcher_get_status(&st);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "next_partition", st.other_partition);
    cJSON_AddStringToObject(root, "other_label", st.other_label);
    return send_json_resp(req, "200 OK", root);
}

static esp_err_t recv_json_body(httpd_req_t *req, cJSON **out_json)
{
    if (!out_json) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = NULL;

    if (req->content_len == 0 || req->content_len > SW_MAX_BODY_BYTES) {
        send_json_err(req, "400 Bad Request", "Invalid JSON body length");
        return ESP_ERR_INVALID_SIZE;
    }

    char *body = (char *)calloc(1, req->content_len + 1U);
    if (!body) {
        send_json_err(req, "500 Internal Server Error", "OOM");
        return ESP_ERR_NO_MEM;
    }

    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            free(body);
            send_json_err(req, "400 Bad Request", "Incomplete request body");
            return ESP_FAIL;
        }
        got += (size_t)r;
    }

    cJSON *json = cJSON_ParseWithLength(body, got);
    free(body);
    if (!json) {
        send_json_err(req, "400 Bad Request", "Malformed JSON");
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = json;
    return ESP_OK;
}

static esp_err_t ota_pull_post_handler(httpd_req_t *req)
{
    cJSON *json = NULL;
    if (recv_json_body(req, &json) != ESP_OK) {
        return ESP_OK;
    }

    const cJSON *j_var = cJSON_GetObjectItemCaseSensitive(json, "variant");
    const cJSON *j_url = cJSON_GetObjectItemCaseSensitive(json, "url");
    const char *variant = (cJSON_IsString(j_var) && j_var->valuestring) ? j_var->valuestring : NULL;
    const char *opt_url = (cJSON_IsString(j_url) && j_url->valuestring && j_url->valuestring[0] != '\0')
                              ? j_url->valuestring
                              : NULL;

    char var_copy[32] = {0};
    char url_copy[256] = {0};
    if (variant) {
        snprintf(var_copy, sizeof(var_copy), "%s", variant);
    }
    if (opt_url) {
        snprintf(url_copy, sizeof(url_copy), "%s", opt_url);
    }
    cJSON_Delete(json);

    esp_err_t err = opengnd_fw_switcher_start_cloud_pull(
        var_copy[0] ? var_copy : NULL,
        url_copy[0] ? url_copy : NULL);

    if (err == ESP_ERR_INVALID_ARG) {
        return send_json_err(req, "400 Bad Request", "Unknown firmware variant and empty URL");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return send_json_err(req, "409 Conflict", "OTA download already in progress");
    }
    if (err == ESP_ERR_NOT_ALLOWED) {
        return send_json_err(req, "400 Bad Request", "NEED STA WIFI -> http://192.168.4.1");
    }
    if (err != ESP_OK) {
        return send_json_err(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "status", "accepted");
    cJSON_AddStringToObject(root, "variant", var_copy[0] ? var_copy : "custom");
    cJSON_AddStringToObject(root, "pull_state", "downloading");
    return send_json_resp(req, "202 Accepted", root);
}

static esp_err_t lang_get_handler(httpd_req_t *req)
{
    ognd_lang_t lang = opengnd_fw_switcher_get_lang();
    const char *lstr = ognd_lang_to_str(lang);
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "lang", lstr);
    cJSON_AddStringToObject(root, "ui_lang", lstr);
    cJSON *sup = cJSON_CreateArray();
    if (sup) {
        cJSON_AddItemToArray(sup, cJSON_CreateString("en"));
        cJSON_AddItemToArray(sup, cJSON_CreateString("zh-CN"));
        cJSON_AddItemToArray(sup, cJSON_CreateString("zh-TW"));
        cJSON_AddItemToArray(sup, cJSON_CreateString("ja"));
        cJSON_AddItemToArray(sup, cJSON_CreateString("ko"));
        cJSON_AddItemToObject(root, "supported", sup);
    }
    return send_json_resp(req, "200 OK", root);
}

static esp_err_t lang_post_handler(httpd_req_t *req)
{
    cJSON *json = NULL;
    if (recv_json_body(req, &json) != ESP_OK) {
        return ESP_OK;
    }

    const cJSON *j_lang = cJSON_GetObjectItemCaseSensitive(json, "lang");
    const cJSON *j_ui_lang = cJSON_GetObjectItemCaseSensitive(json, "ui_lang");
    const char *raw = NULL;
    if (cJSON_IsString(j_lang) && j_lang->valuestring) {
        raw = j_lang->valuestring;
    } else if (cJSON_IsString(j_ui_lang) && j_ui_lang->valuestring) {
        raw = j_ui_lang->valuestring;
    }
    if (!raw) {
        cJSON_Delete(json);
        return send_json_err(req, "400 Bad Request", "Missing 'lang' or 'ui_lang'");
    }

    ognd_lang_t next = ognd_lang_from_str(raw);
    cJSON_Delete(json);

    esp_err_t err = opengnd_fw_switcher_set_lang(next, true);
    const char *lstr = ognd_lang_to_str(next);

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }
    cJSON_AddBoolToObject(root, "ok", err == ESP_OK);
    cJSON_AddStringToObject(root, "lang", lstr);
    cJSON_AddStringToObject(root, "ui_lang", lstr);
    if (err != ESP_OK) {
        cJSON_AddStringToObject(root, "warning", esp_err_to_name(err));
    }
    return send_json_resp(req, "200 OK", root);
}

esp_err_t opengnd_fw_switcher_register_httpd(httpd_handle_t srv)
{
    if (!srv) {
        return ESP_ERR_INVALID_ARG;
    }
    const httpd_uri_t routes[] = {
        {.uri = "/api/system/ota-slots", .method = HTTP_GET,     .handler = ota_slots_get_handler, .user_ctx = NULL},
        {.uri = "/api/system/ota-slots", .method = HTTP_OPTIONS, .handler = ota_options_handler,   .user_ctx = NULL},
        {.uri = "/api/system/ota-swap",  .method = HTTP_POST,    .handler = ota_swap_post_handler, .user_ctx = NULL},
        {.uri = "/api/system/ota-swap",  .method = HTTP_OPTIONS, .handler = ota_options_handler,   .user_ctx = NULL},
        {.uri = "/api/system/ota-pull",  .method = HTTP_POST,    .handler = ota_pull_post_handler, .user_ctx = NULL},
        {.uri = "/api/system/ota-pull",  .method = HTTP_OPTIONS, .handler = ota_options_handler,   .user_ctx = NULL},
        {.uri = "/api/v1/system/lang",   .method = HTTP_GET,     .handler = lang_get_handler,      .user_ctx = NULL},
        {.uri = "/api/v1/system/lang",   .method = HTTP_POST,    .handler = lang_post_handler,     .user_ctx = NULL},
        {.uri = "/api/v1/system/lang",   .method = HTTP_OPTIONS, .handler = ota_options_handler,   .user_ctx = NULL},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        esp_err_t err = httpd_register_uri_handler(srv, &routes[i]);
        if (err != ESP_OK && err != ESP_ERR_HTTPD_HANDLER_EXISTS) {
            ESP_LOGW(TAG, "Register %s returned %s", routes[i].uri, esp_err_to_name(err));
        }
    }
    return ESP_OK;
}
