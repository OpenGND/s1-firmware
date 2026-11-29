/**
 * @file convoai_config.h
 * @brief OpenGND SKU-01 ConvoAI Configuration, NVS Persistence & 5 Live Personas
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CONVOAI_CONFIG_H
#define CONVOAI_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"
#include "opengnd_i18n.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CONVOAI_FW_VERSION              "1.1.0"
#define CONVOAI_FW_VARIANT              "convoai-clock"
#define CONVOAI_DEFAULT_CLOUD_URL       "https://test.opengnd.com"
#define CONVOAI_LIVE_PERSONA_COUNT      6
#define CONVOAI_LOCAL_PERSONA_ID        "local_buddy"

typedef struct {
    const char *id;
    const char *avatar_id;
    const char *short_tag;
    const char *title_en;
    const char *title_zh_cn;
    const char *title_zh_tw;
    const char *title_ja;
    const char *title_ko;
    const char *desc_en;
    const char *desc_zh_cn;
    const char *desc_zh_tw;
    const char *desc_ja;
    const char *desc_ko;
} convoai_persona_def_t;

typedef struct {
    char        cloud_base_url[160];
    char        device_token[256];
    char        live_persona_id[48];
    char        role_display_name[48];
    uint8_t     volume;
    bool        muted;
    bool        tts_enabled;
    uint8_t     brightness_pct;
    bool        auto_brightness;
    bool        time_24h;
    int32_t     tz_offset_min;
    bool        knob_invert;
    bool        dark_quiet_mode;
    ognd_lang_t ui_lang;
    char        ui_lang_raw[20];
} convoai_config_t;

void convoai_config_init_and_load(void);
void convoai_config_get_snapshot(convoai_config_t *out_cfg);

const convoai_persona_def_t *convoai_persona_get(int index);
bool convoai_persona_is_local(const char *persona_id);
const char *convoai_persona_wire_id(const char *persona_id);
const char *convoai_role_display_name(const convoai_config_t *cfg, const convoai_persona_def_t *role);
int convoai_persona_find_index(const char *persona_id);
const convoai_persona_def_t *convoai_persona_get_active(void);
const char *convoai_persona_localized_title(const convoai_persona_def_t *p, ognd_lang_t lang);
const char *convoai_persona_localized_desc(const convoai_persona_def_t *p, ognd_lang_t lang);

esp_err_t convoai_config_set_role_profile(const char *persona_id, const char *display_name);
uint8_t convoai_config_adjust_volume(int delta);
void convoai_config_adjust_local_volume(int steps);
void convoai_config_adjust_local_brightness(int steps);
void convoai_config_toggle_auto_brightness(void);
void convoai_config_save_local_settings(bool save_volume, bool save_display);
uint8_t convoai_config_effective_brightness(const convoai_config_t *cfg);
bool convoai_config_toggle_muted(void);
void convoai_config_set_lang(ognd_lang_t lang, const char *raw_tag, bool persist_nvs);
void convoai_config_set_dark_quiet(bool dark_quiet);

cJSON *convoai_config_to_cjson(void);
bool convoai_config_save_cloud_credentials(const char *base, const char *token);
bool convoai_config_apply_cjson(const cJSON *json,
                                bool persist_nvs,
                                bool *out_reboot,
                                bool *out_cloud_reconnect);

void convoai_format_device_id_hex(char *out, size_t cap);
void convoai_format_device_mac_colon(char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* CONVOAI_CONFIG_H */
