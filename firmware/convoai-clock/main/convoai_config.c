/**
 * @file convoai_config.c
 * @brief OpenGND SKU-01 ConvoAI Configuration, NVS Persistence & 5 Live Personas
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "convoai_config.h"
#include "convoai_avatars.h"
#include "opengnd_fw_switcher.h"
#include "opengnd_webota.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "convoai_cfg";

/* Shared NVS keys in `ognd_cfg` namespace (all <= 15 chars) */
#define CA_NVS_CLOUD_URL        "ca_cloud_url"
#define CA_NVS_DEV_TOK          "ca_dev_tok"
#define CA_NVS_PERSONA          "ca_persona"
#define CA_NVS_ROLE_NAME        "ca_role_name"
#define CA_NVS_VOL              "ca_vol"
#define CA_NVS_MUTED            "ca_muted"
#define CA_NVS_TTS              "ca_tts"
#define CA_NVS_BRIGHT           "ca_bright"
#define CA_NVS_AUTO_BRIGHT      "ca_auto_bright"
#define CA_NVS_TIME_24H         "ca_24h"
#define CA_NVS_TZ_MIN           "ca_tz_min"
#define CA_NVS_KNOB_INV         "ca_knob_inv"

static const convoai_persona_def_t s_personas[CONVOAI_LIVE_PERSONA_COUNT] = {
    {
        .id = CONVOAI_LOCAL_PERSONA_ID,
        .avatar_id = "nova",
        .short_tag = "NOVA",
        .title_en = "Nova",
        .title_zh_cn = "星诺",
        .title_zh_tw = "星諾",
        .title_ja = "ノヴァ",
        .title_ko = "노바",
        .desc_en = "Talk through Desktop over USB or local Wi-Fi",
        .desc_zh_cn = "通过 USB 或局域网与桌面端对讲",
        .desc_zh_tw = "透過 USB 或區域網路與桌面端對講",
        .desc_ja = "USB または LAN でデスクトップと会話",
        .desc_ko = "USB 또는 LAN으로 데스크톱과 대화",
    },
    {
        .id = "secretary",
        .avatar_id = "bmo",
        .short_tag = "BMO",
        .title_en = "Secretary",
        .title_zh_cn = "全能秘书",
        .title_zh_tw = "全能秘書",
        .title_ja = "セクレタリー",
        .title_ko = "비서",
        .desc_en = "Summarize progress and next actions",
        .desc_zh_cn = "总结进度和待办",
        .desc_zh_tw = "總結進度和待辦",
        .desc_ja = "進捗と次の作業を要約",
        .desc_ko = "진행 상황과 할 일 요약",
    },
    {
        .id = "healer",
        .avatar_id = "neko",
        .short_tag = "HEALER",
        .title_en = "Healer",
        .title_zh_cn = "治愈系搭子",
        .title_zh_tw = "療癒系搭檔",
        .title_ja = "ヒーラー",
        .title_ko = "힐러",
        .desc_en = "Supportive, calm conversation",
        .desc_zh_cn = "温和陪伴与鼓励",
        .desc_zh_tw = "溫和陪伴與鼓勵",
        .desc_ja = "穏やかな会話と励まし",
        .desc_ko = "차분한 대화와 격려",
    },
    {
        .id = "mentor",
        .avatar_id = "panda",
        .short_tag = "MENTOR",
        .title_en = "Mentor",
        .title_zh_cn = "严厉导师",
        .title_zh_tw = "嚴厲導師",
        .title_ja = "メンター",
        .title_ko = "멘토",
        .desc_en = "Direct feedback and actionable advice",
        .desc_zh_cn = "直接反馈和改进建议",
        .desc_zh_tw = "直接回饋與改進建議",
        .desc_ja = "率直な指摘と改善案",
        .desc_ko = "직접적인 피드백과 조언",
    },
    {
        .id = "geek",
        .avatar_id = "duck",
        .short_tag = "GEEK",
        .title_en = "Geek",
        .title_zh_cn = "极客技术流",
        .title_zh_tw = "極客技術流",
        .title_ja = "ギーク",
        .title_ko = "기술파",
        .desc_en = "Technical debugging and trade-offs",
        .desc_zh_cn = "排错与技术方案比较",
        .desc_zh_tw = "排錯與技術方案比較",
        .desc_ja = "技術的な問題解決",
        .desc_ko = "기술 문제 해결",
    },
    {
        .id = "prankster",
        .avatar_id = "fox",
        .short_tag = "JOKER",
        .title_en = "Prankster",
        .title_zh_cn = "吐槽役",
        .title_zh_tw = "吐槽役",
        .title_ja = "ムードメーカー",
        .title_ko = "장난꾸러기",
        .desc_en = "Playful conversation and light humor",
        .desc_zh_cn = "轻松聊天与幽默吐槽",
        .desc_zh_tw = "輕鬆聊天與幽默吐槽",
        .desc_ja = "ユーモアのある会話",
        .desc_ko = "유머러스한 대화",
    },
};

static SemaphoreHandle_t s_cfg_lock = NULL;
static convoai_config_t s_cfg = {0};

static void lock_cfg(void)
{
    if (!s_cfg_lock) {
        s_cfg_lock = xSemaphoreCreateMutex();
    }
    if (s_cfg_lock) {
        xSemaphoreTake(s_cfg_lock, portMAX_DELAY);
    }
}

static void unlock_cfg(void)
{
    if (s_cfg_lock) {
        xSemaphoreGive(s_cfg_lock);
    }
}

static void sanitize_url(char *dst, size_t cap, const char *src, const char *def_val)
{
    if (!dst || cap == 0U) return;
    const char *in = (src && src[0]) ? src : def_val;
    snprintf(dst, cap, "%s", in ? in : "");
    size_t n = strlen(dst);
    while (n > 0U && dst[n - 1U] == '/') {
        dst[--n] = '\0';
    }
}

static void apply_tz_posix(int32_t tz_offset_min)
{
    /* POSIX TZ sign is inverted relative to UTC offset: UTC+8 => UTC-8 */
    int sign_inv = (tz_offset_min >= 0) ? -1 : 1;
    int abs_min = (tz_offset_min >= 0) ? (int)tz_offset_min : (int)(-tz_offset_min);
    int hh = abs_min / 60;
    int mm = abs_min % 60;
    char tz_buf[24];
    if (mm == 0) {
        snprintf(tz_buf, sizeof(tz_buf), "UTC%c%d", (sign_inv < 0) ? '-' : '+', hh);
    } else {
        snprintf(tz_buf, sizeof(tz_buf), "UTC%c%d:%02d", (sign_inv < 0) ? '-' : '+', hh, mm);
    }
    setenv("TZ", tz_buf, 1);
    tzset();
}

void convoai_config_init_and_load(void)
{
    lock_cfg();
    memset(&s_cfg, 0, sizeof(s_cfg));

    char tmp[256] = {0};
    (void)opengnd_nvs_get_str(CA_NVS_CLOUD_URL, tmp, sizeof(tmp), CONVOAI_DEFAULT_CLOUD_URL);
    sanitize_url(s_cfg.cloud_base_url, sizeof(s_cfg.cloud_base_url), tmp, CONVOAI_DEFAULT_CLOUD_URL);

    (void)opengnd_nvs_get_str(CA_NVS_DEV_TOK, s_cfg.device_token, sizeof(s_cfg.device_token), "");

    (void)opengnd_nvs_get_str(CA_NVS_PERSONA, tmp, sizeof(tmp), s_personas[0].id);
    int pidx = convoai_persona_find_index(tmp);
    snprintf(s_cfg.live_persona_id, sizeof(s_cfg.live_persona_id), "%s",
             s_personas[(pidx >= 0) ? pidx : 0].id);

    (void)opengnd_nvs_get_str(CA_NVS_ROLE_NAME, tmp, sizeof(tmp), "");
    char *name = strchr(tmp, '\n');
    if (name) {
        *name++ = '\0';
        if (strcmp(tmp, s_cfg.live_persona_id) == 0) {
            snprintf(s_cfg.role_display_name, sizeof(s_cfg.role_display_name), "%.*s",
                     (int)sizeof(s_cfg.role_display_name) - 1, name);
        }
    }

    (void)opengnd_nvs_get_str(CA_NVS_VOL, tmp, sizeof(tmp), "80");
    int vol = atoi(tmp);
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    s_cfg.volume = (uint8_t)vol;

    (void)opengnd_nvs_get_str(CA_NVS_MUTED, tmp, sizeof(tmp), "0");
    s_cfg.muted = (atoi(tmp) != 0);

    (void)opengnd_nvs_get_str(CA_NVS_TTS, tmp, sizeof(tmp), "1");
    s_cfg.tts_enabled = (atoi(tmp) != 0);

    (void)opengnd_nvs_get_str(CA_NVS_BRIGHT, tmp, sizeof(tmp), "85");
    int br = atoi(tmp);
    if (br < 10) br = 10;
    if (br > 100) br = 100;
    s_cfg.brightness_pct = (uint8_t)br;
    (void)opengnd_nvs_get_str(CA_NVS_AUTO_BRIGHT, tmp, sizeof(tmp), "1");
    s_cfg.auto_brightness = (atoi(tmp) != 0);

    (void)opengnd_nvs_get_str(CA_NVS_TIME_24H, tmp, sizeof(tmp), "1");
    s_cfg.time_24h = (atoi(tmp) != 0);

    (void)opengnd_nvs_get_str(CA_NVS_TZ_MIN, tmp, sizeof(tmp), "480");
    int tz = atoi(tmp);
    if (tz < -720 || tz > 840) tz = 480;
    s_cfg.tz_offset_min = (int32_t)tz;
    apply_tz_posix(s_cfg.tz_offset_min);

    (void)opengnd_nvs_get_str(CA_NVS_KNOB_INV, tmp, sizeof(tmp), "0");
    s_cfg.knob_invert = (atoi(tmp) != 0);

    (void)opengnd_nvs_get_str(OGND_I18N_NVS_KEY, s_cfg.ui_lang_raw, sizeof(s_cfg.ui_lang_raw), "en");
    if (!s_cfg.ui_lang_raw[0]) {
        snprintf(s_cfg.ui_lang_raw, sizeof(s_cfg.ui_lang_raw), "en");
    }
    s_cfg.ui_lang = ognd_lang_from_str(s_cfg.ui_lang_raw);
    unlock_cfg();

    ESP_LOGI(TAG, "Loaded ConvoAI config: cloud=%s persona=%s paired=%d lang=%s",
             s_cfg.cloud_base_url,
             s_cfg.live_persona_id,
             s_cfg.device_token[0] != '\0',
             s_cfg.ui_lang_raw);
}

void convoai_config_get_snapshot(convoai_config_t *out_cfg)
{
    if (!out_cfg) return;
    lock_cfg();
    *out_cfg = s_cfg;
    unlock_cfg();
}

const convoai_persona_def_t *convoai_persona_get(int index)
{
    if (index < 0 || index >= CONVOAI_LIVE_PERSONA_COUNT) {
        return &s_personas[0];
    }
    return &s_personas[index];
}

int convoai_persona_find_index(const char *persona_id)
{
    if (!persona_id || !persona_id[0]) {
        return -1;
    }
    static const char * const previous_ids[CONVOAI_LIVE_PERSONA_COUNT] = {
        "local", "nova_night_radio", "mia_coach", "marcus_interviewer", "quack_rubber_duck", "duo_podcast_live",
    };
    for (int i = 0; i < CONVOAI_LIVE_PERSONA_COUNT; ++i) {
        if (strcasecmp(s_personas[i].id, persona_id) == 0 ||
            strcasecmp(previous_ids[i], persona_id) == 0) {
            return i;
        }
    }
    return -1;
}

bool convoai_persona_is_local(const char *persona_id)
{
    return persona_id && strcmp(persona_id, CONVOAI_LOCAL_PERSONA_ID) == 0;
}

const char *convoai_persona_wire_id(const char *persona_id)
{
    return convoai_persona_is_local(persona_id) ? "local" : persona_id;
}

const char *convoai_role_display_name(const convoai_config_t *cfg, const convoai_persona_def_t *role)
{
    return cfg->role_display_name[0] ? cfg->role_display_name
                                   : convoai_avatar_display_name(role->avatar_id, cfg->ui_lang);
}

const convoai_persona_def_t *convoai_persona_get_active(void)
{
    lock_cfg();
    int idx = convoai_persona_find_index(s_cfg.live_persona_id);
    unlock_cfg();
    return convoai_persona_get((idx >= 0) ? idx : 0);
}

const char *convoai_persona_localized_title(const convoai_persona_def_t *p, ognd_lang_t lang)
{
    if (!p) return "";
    return ognd_i18n_pick5(lang, p->title_en, p->title_zh_cn, p->title_zh_tw, p->title_ja, p->title_ko);
}

const char *convoai_persona_localized_desc(const convoai_persona_def_t *p, ognd_lang_t lang)
{
    if (!p) return "";
    return ognd_i18n_pick5(lang, p->desc_en, p->desc_zh_cn, p->desc_zh_tw, p->desc_ja, p->desc_ko);
}

esp_err_t convoai_config_set_role_profile(const char *persona_id, const char *display_name)
{
    int idx = convoai_persona_find_index(persona_id);
    if (idx < 0 || (display_name && (strlen(display_name) >= sizeof(s_cfg.role_display_name)
                                     || strchr(display_name, '\n') || strchr(display_name, '\r')))) {
        return ESP_ERR_INVALID_ARG;
    }

    const char *role = s_personas[idx].id;
    lock_cfg();
    const bool role_changed = strcmp(role, s_cfg.live_persona_id) != 0;
    const char *name = display_name ? display_name : (role_changed ? "" : s_cfg.role_display_name);
    const bool name_changed = strcmp(name, s_cfg.role_display_name) != 0;
    esp_err_t result = ESP_OK;
    if (role_changed || name_changed) {
        char saved[sizeof(s_cfg.live_persona_id) + sizeof(s_cfg.role_display_name)];
        snprintf(saved, sizeof(saved), "%s\n%s", role, name);
        result = opengnd_nvs_set_str(CA_NVS_ROLE_NAME, saved);
        if (result == ESP_OK && role_changed) result = opengnd_nvs_set_str(CA_NVS_PERSONA, role);
        if (result == ESP_OK) {
            snprintf(s_cfg.live_persona_id, sizeof(s_cfg.live_persona_id), "%s", role);
            if (name_changed) snprintf(s_cfg.role_display_name, sizeof(s_cfg.role_display_name), "%s", name);
        }
    }
    unlock_cfg();
    return result;
}

static uint8_t step_volume_locked(int steps, int minimum)
{
    int volume = (int)s_cfg.volume + steps * 5;
    if (volume < minimum) volume = minimum;
    if (volume > 100) volume = 100;
    s_cfg.volume = (uint8_t)volume;
    return s_cfg.volume;
}

uint8_t convoai_config_adjust_volume(int delta)
{
    lock_cfg();
    uint8_t volume = step_volume_locked(s_cfg.knob_invert ? -delta : delta, 5);
    unlock_cfg();
    return volume;
}

static void save_volume_nvs(uint8_t volume)
{
    char value[4];
    snprintf(value, sizeof(value), "%u", (unsigned)volume);
    (void)opengnd_nvs_set_str(CA_NVS_VOL, value);
}

void convoai_config_adjust_local_volume(int steps)
{
    lock_cfg();
    step_volume_locked(steps, 0);
    unlock_cfg();
}

uint8_t convoai_config_effective_brightness(const convoai_config_t *cfg)
{
    const uint8_t night_cap = 24U;
    return cfg->auto_brightness && cfg->dark_quiet_mode && cfg->brightness_pct > night_cap
        ? night_cap : cfg->brightness_pct;
}

void convoai_config_adjust_local_brightness(int steps)
{
    lock_cfg();
    int brightness = (int)convoai_config_effective_brightness(&s_cfg) + steps * 5;
    if (brightness < 10) brightness = 10;
    if (brightness > 100) brightness = 100;
    s_cfg.brightness_pct = (uint8_t)brightness;
    s_cfg.auto_brightness = false;
    unlock_cfg();
}

void convoai_config_toggle_auto_brightness(void)
{
    lock_cfg();
    s_cfg.auto_brightness = !s_cfg.auto_brightness;
    unlock_cfg();
}

static void save_brightness_nvs(uint8_t brightness)
{
    char value[4];
    snprintf(value, sizeof(value), "%u", (unsigned)brightness);
    (void)opengnd_nvs_set_str(CA_NVS_BRIGHT, value);
}

static void save_auto_brightness_nvs(bool enabled)
{
    (void)opengnd_nvs_set_str(CA_NVS_AUTO_BRIGHT, enabled ? "1" : "0");
}

void convoai_config_save_local_settings(bool save_volume, bool save_display)
{
    lock_cfg();
    if (save_volume) save_volume_nvs(s_cfg.volume);
    if (save_display) {
        save_brightness_nvs(s_cfg.brightness_pct);
        save_auto_brightness_nvs(s_cfg.auto_brightness);
    }
    unlock_cfg();
}

bool convoai_config_toggle_muted(void)
{
    lock_cfg();
    s_cfg.muted = !s_cfg.muted;
    bool next = s_cfg.muted;
    unlock_cfg();
    (void)opengnd_nvs_set_str(CA_NVS_MUTED, next ? "1" : "0");
    return next;
}

void convoai_config_set_lang(ognd_lang_t lang, const char *raw_tag, bool persist_nvs)
{
    const char *tag = (raw_tag && raw_tag[0]) ? raw_tag : ognd_lang_to_str(lang);
    lock_cfg();
    s_cfg.ui_lang = lang;
    snprintf(s_cfg.ui_lang_raw, sizeof(s_cfg.ui_lang_raw), "%.*s",
             (int)(sizeof(s_cfg.ui_lang_raw) - 1U), tag);
    unlock_cfg();
    if (persist_nvs) {
        (void)opengnd_nvs_set_str(OGND_I18N_NVS_KEY, tag);
    }
}

void convoai_config_set_dark_quiet(bool dark_quiet)
{
    lock_cfg();
    s_cfg.dark_quiet_mode = dark_quiet;
    unlock_cfg();
}

void convoai_format_device_id_hex(char *out, size_t cap)
{
    if (!out || cap == 0U) return;
    uint8_t mac[6] = {0};
    (void)esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, cap, "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void convoai_format_device_mac_colon(char *out, size_t cap)
{
    if (!out || cap == 0U) return;
    uint8_t mac[6] = {0};
    (void)esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, cap, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

cJSON *convoai_config_to_cjson(void)
{
    convoai_config_t cfg;
    convoai_config_get_snapshot(&cfg);

    char dev_id[16] = {0};
    convoai_format_device_id_hex(dev_id, sizeof(dev_id));
    const convoai_persona_def_t *ap = convoai_persona_get_active();

    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;

    cJSON_AddStringToObject(root, "schema", "opengnd.device.config.v1");
    cJSON_AddStringToObject(root, "device_id", dev_id);
    cJSON_AddStringToObject(root, "fw_variant", CONVOAI_FW_VARIANT);
    cJSON_AddStringToObject(root, "fw_version", CONVOAI_FW_VERSION);

    cJSON_AddStringToObject(root, "cloud_base_url", cfg.cloud_base_url);
    cJSON_AddBoolToObject(root, "device_paired", cfg.device_token[0] != '\0');
    cJSON_AddStringToObject(root, "live_persona_id", cfg.live_persona_id);
    cJSON_AddStringToObject(root, "local_talk_role", convoai_persona_wire_id(cfg.live_persona_id));
    cJSON_AddBoolToObject(root, "has_agora_license", false);

    cJSON *controls = cJSON_CreateObject();
    cJSON_AddStringToObject(controls, "knob_mode", "auto");
    cJSON_AddBoolToObject(controls, "knob_invert", cfg.knob_invert);
    cJSON_AddItemToObject(root, "controls", controls);

    cJSON *persona = cJSON_CreateObject();
    cJSON_AddStringToObject(persona, "live_persona_id", cfg.live_persona_id);
    cJSON_AddStringToObject(persona, "avatar_id", ap->avatar_id);
    cJSON_AddStringToObject(persona, "avatar_name", convoai_role_display_name(&cfg, ap));
    cJSON_AddStringToObject(persona, "custom_name", cfg.role_display_name);
    cJSON_AddStringToObject(persona, "title", convoai_persona_localized_title(ap, cfg.ui_lang));
    cJSON_AddItemToObject(root, "persona", persona);

    cJSON *audio = cJSON_CreateObject();
    cJSON_AddNumberToObject(audio, "volume", (double)cfg.volume);
    cJSON_AddBoolToObject(audio, "muted", cfg.muted);
    cJSON_AddBoolToObject(audio, "tts_enabled", cfg.tts_enabled);
    cJSON_AddItemToObject(root, "audio", audio);

    cJSON *display = cJSON_CreateObject();
    cJSON_AddNumberToObject(display, "brightness_pct", (double)cfg.brightness_pct);
    cJSON_AddBoolToObject(display, "auto_brightness", cfg.auto_brightness);
    cJSON_AddBoolToObject(display, "time_24h", cfg.time_24h);
    cJSON_AddNumberToObject(display, "tz_offset_min", (double)cfg.tz_offset_min);
    cJSON_AddItemToObject(root, "display", display);

    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "ui_lang", cfg.ui_lang_raw[0] ? cfg.ui_lang_raw : ognd_lang_to_str(cfg.ui_lang));
    cJSON_AddBoolToObject(sys, "dark_quiet_mode", cfg.dark_quiet_mode);
    cJSON_AddItemToObject(root, "system", sys);

    return root;
}

static void sync_wall_clock_obj(const cJSON *obj, bool persist_nvs, int32_t *io_tz_min)
{
    if (!cJSON_IsObject(obj)) return;
    const cJSON *j_tz = cJSON_GetObjectItemCaseSensitive(obj, "tz_offset_min");
    if (cJSON_IsNumber(j_tz)) {
        int tz = (int)j_tz->valuedouble;
        if (tz >= -720 && tz <= 840) {
            *io_tz_min = (int32_t)tz;
            apply_tz_posix((int32_t)tz);
            if (persist_nvs) {
                char buf[16];
                snprintf(buf, sizeof(buf), "%d", tz);
                (void)opengnd_nvs_set_str(CA_NVS_TZ_MIN, buf);
            }
        }
    }
    const cJSON *j_ts = cJSON_GetObjectItemCaseSensitive(obj, "unix_ts");
    if (cJSON_IsNumber(j_ts) && j_ts->valuedouble > 1700000000.0) {
        struct timeval tv = {
            .tv_sec = (time_t)j_ts->valuedouble,
            .tv_usec = 0,
        };
        settimeofday(&tv, NULL);
    }
}

bool convoai_config_save_cloud_credentials(const char *base, const char *token)
{
    if (strncmp(base, "https://", sizeof("https://") - 1U) != 0 ||
        strlen(base) <= sizeof("https://") - 1U || strlen(base) >= sizeof(s_cfg.cloud_base_url) ||
        !token[0] || strlen(token) >= sizeof(s_cfg.device_token)) return false;

    lock_cfg();
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(OPENGND_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, CA_NVS_CLOUD_URL, base);
        if (err == ESP_OK) err = nvs_set_str(nvs, CA_NVS_DEV_TOK, token);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    unlock_cfg();
    return err == ESP_OK;
}

bool convoai_config_apply_cjson(const cJSON *json,
                                bool persist_nvs,
                                bool *out_reboot,
                                bool *out_cloud_reconnect)
{
    if (!cJSON_IsObject(json)) return false;
    if (out_reboot) *out_reboot = false;
    if (out_cloud_reconnect) *out_cloud_reconnect = false;

    /* Unwrap nested `device_config` if sent by cloud `config_sync` */
    const cJSON *j_nested_dc = cJSON_GetObjectItemCaseSensitive(json, "device_config");
    const cJSON *src = cJSON_IsObject(j_nested_dc) ? j_nested_dc : json;

    const cJSON *j_ctrl = cJSON_GetObjectItemCaseSensitive(src, "controls");
    const cJSON *j_aud  = cJSON_GetObjectItemCaseSensitive(src, "audio");
    const cJSON *j_disp = cJSON_GetObjectItemCaseSensitive(src, "display");
    const cJSON *j_sys  = cJSON_GetObjectItemCaseSensitive(src, "system");

    bool cloud_changed = false;

    lock_cfg();
    sync_wall_clock_obj(json, persist_nvs, &s_cfg.tz_offset_min);
    sync_wall_clock_obj(src, persist_nvs, &s_cfg.tz_offset_min);
    if (cJSON_IsObject(j_disp)) {
        sync_wall_clock_obj(j_disp, persist_nvs, &s_cfg.tz_offset_min);
    }

    const cJSON *j_ssid = cJSON_GetObjectItemCaseSensitive(src, "wifi_ssid");
    const cJSON *j_pass = cJSON_GetObjectItemCaseSensitive(src, "wifi_pass");
    const cJSON *j_ota  = cJSON_GetObjectItemCaseSensitive(src, "ota_base_url");
    if (persist_nvs) {
        if (cJSON_IsString(j_ssid) && j_ssid->valuestring && j_ssid->valuestring[0]) {
            (void)opengnd_nvs_set_str(OPENGND_NVS_KEY_WIFI_SSID, j_ssid->valuestring);
        }
        if (cJSON_IsString(j_pass) && j_pass->valuestring) {
            (void)opengnd_nvs_set_str(OPENGND_NVS_KEY_WIFI_PASS, j_pass->valuestring);
        }
        if (cJSON_IsString(j_ota) && j_ota->valuestring) {
            (void)opengnd_nvs_set_str(OPENGND_NVS_KEY_OTA_BASE_URL, j_ota->valuestring);
        }
    }

    const cJSON *j_cloud = cJSON_GetObjectItemCaseSensitive(src, "cloud_base_url");
    if (!j_cloud) j_cloud = cJSON_GetObjectItemCaseSensitive(json, "cloud_base_url");
    if (cJSON_IsString(j_cloud) && j_cloud->valuestring && j_cloud->valuestring[0]) {
        char norm[160] = {0};
        sanitize_url(norm, sizeof(norm), j_cloud->valuestring, CONVOAI_DEFAULT_CLOUD_URL);
        if (strcmp(norm, s_cfg.cloud_base_url) != 0) {
            snprintf(s_cfg.cloud_base_url, sizeof(s_cfg.cloud_base_url), "%s", norm);
            cloud_changed = true;
            if (persist_nvs) {
                (void)opengnd_nvs_set_str(CA_NVS_CLOUD_URL, s_cfg.cloud_base_url);
            }
        }
    }

    const cJSON *j_tok = cJSON_GetObjectItemCaseSensitive(src, "device_token");
    if (!j_tok) j_tok = cJSON_GetObjectItemCaseSensitive(json, "device_token");
    if (cJSON_IsString(j_tok) && j_tok->valuestring) {
        if (strcmp(j_tok->valuestring, s_cfg.device_token) != 0) {
            snprintf(s_cfg.device_token, sizeof(s_cfg.device_token), "%.*s",
                     (int)(sizeof(s_cfg.device_token) - 1U), j_tok->valuestring);
            cloud_changed = true;
            if (persist_nvs) {
                (void)opengnd_nvs_set_str(CA_NVS_DEV_TOK, s_cfg.device_token);
            }
        }
    }

    const cJSON *j_lang = cJSON_IsObject(j_sys) ? cJSON_GetObjectItemCaseSensitive(j_sys, "ui_lang") : NULL;
    if (!j_lang) j_lang = cJSON_GetObjectItemCaseSensitive(src, "ui_lang");
    if (!j_lang) j_lang = cJSON_GetObjectItemCaseSensitive(json, "ui_lang");
    if (!j_lang) j_lang = cJSON_GetObjectItemCaseSensitive(src, "lang");
    if (cJSON_IsString(j_lang) && j_lang->valuestring && j_lang->valuestring[0]) {
        ognd_lang_t nl = ognd_lang_from_str(j_lang->valuestring);
        s_cfg.ui_lang = nl;
        snprintf(s_cfg.ui_lang_raw, sizeof(s_cfg.ui_lang_raw), "%.*s",
                 (int)(sizeof(s_cfg.ui_lang_raw) - 1U), j_lang->valuestring);
        unlock_cfg();
        (void)opengnd_fw_switcher_set_lang(nl, false);
        if (persist_nvs) {
            (void)opengnd_nvs_set_str(OGND_I18N_NVS_KEY, s_cfg.ui_lang_raw);
        }
        lock_cfg();
    }

    const cJSON *ctrl_src = cJSON_IsObject(j_ctrl) ? j_ctrl : src;
    const cJSON *j_kinv = cJSON_GetObjectItemCaseSensitive(ctrl_src, "knob_invert");
    if (cJSON_IsBool(j_kinv)) {
        s_cfg.knob_invert = cJSON_IsTrue(j_kinv);
        if (persist_nvs) {
            (void)opengnd_nvs_set_str(CA_NVS_KNOB_INV, s_cfg.knob_invert ? "1" : "0");
        }
    }

    const cJSON *disp_src = cJSON_IsObject(j_disp) ? j_disp : src;
    const cJSON *j_br  = cJSON_GetObjectItemCaseSensitive(disp_src, "brightness_pct");
    const cJSON *j_24h = cJSON_GetObjectItemCaseSensitive(disp_src, "time_24h");
    const cJSON *j_auto = cJSON_GetObjectItemCaseSensitive(disp_src, "auto_brightness");
    if (cJSON_IsNumber(j_br)) {
        int br = (int)j_br->valuedouble;
        if (br < 10) br = 10;
        if (br > 100) br = 100;
        s_cfg.brightness_pct = (uint8_t)br;
        if (persist_nvs) {
            save_brightness_nvs(s_cfg.brightness_pct);
        }
    }
    if (cJSON_IsBool(j_auto)) {
        s_cfg.auto_brightness = cJSON_IsTrue(j_auto);
        if (persist_nvs) save_auto_brightness_nvs(s_cfg.auto_brightness);
    }
    if (cJSON_IsBool(j_24h)) {
        s_cfg.time_24h = cJSON_IsTrue(j_24h);
        if (persist_nvs) {
            (void)opengnd_nvs_set_str(CA_NVS_TIME_24H, s_cfg.time_24h ? "1" : "0");
        }
    }

    const cJSON *aud_src = cJSON_IsObject(j_aud) ? j_aud : src;
    const cJSON *j_vol = cJSON_GetObjectItemCaseSensitive(aud_src, "volume");
    const cJSON *j_mut = cJSON_GetObjectItemCaseSensitive(aud_src, "muted");
    const cJSON *j_tts = cJSON_GetObjectItemCaseSensitive(aud_src, "tts_enabled");
    if (cJSON_IsNumber(j_vol)) {
        int v = (int)j_vol->valuedouble;
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        s_cfg.volume = (uint8_t)v;
        if (persist_nvs) {
            save_volume_nvs(s_cfg.volume);
        }
    }
    if (cJSON_IsBool(j_mut)) {
        s_cfg.muted = cJSON_IsTrue(j_mut);
        if (persist_nvs) {
            (void)opengnd_nvs_set_str(CA_NVS_MUTED, s_cfg.muted ? "1" : "0");
        }
    }
    if (cJSON_IsBool(j_tts)) {
        s_cfg.tts_enabled = cJSON_IsTrue(j_tts);
        if (persist_nvs) {
            (void)opengnd_nvs_set_str(CA_NVS_TTS, s_cfg.tts_enabled ? "1" : "0");
        }
    }

    const cJSON *j_reb = cJSON_GetObjectItemCaseSensitive(src, "reboot");
    if (cJSON_IsTrue(j_reb) && out_reboot) {
        *out_reboot = true;
    }
    unlock_cfg();

    if (out_cloud_reconnect) {
        *out_cloud_reconnect = cloud_changed;
    }
    return true;
}
