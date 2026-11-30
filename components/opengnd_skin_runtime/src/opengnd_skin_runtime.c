/**
 * @file opengnd_skin_runtime.c
 * @brief OpenGND SKU-01 Zero-Recompile `.gndskin` Hot-Swap Runtime Implementation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "opengnd_skin_runtime.h"
#include "board_pins.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "ognd_skin";

#define SKIN_NVS_NAMESPACE      "ognd_cfg"
#define SKIN_NVS_KEY_SYS_PROMPT "sys_prompt"
#define SKIN_MAX_LISTENERS      4U
#define SKIN_STREAM_CHUNK       4096U
#define SKIN_MANIFEST_MAX_BYTES 16384U

static SemaphoreHandle_t s_skin_lock = NULL;
static bool s_initialized = false;
static volatile bool s_upload_busy = false;
static opengnd_skin_meta_t s_active_skin;
static opengnd_skin_reload_cb_t s_listeners[SKIN_MAX_LISTENERS];
static size_t s_listener_count = 0;

/* XIP mmap state for `emote_gen` (`0xF00000`, 1 MB) */
static esp_partition_mmap_handle_t s_emote_mmap_handle = 0;
static const uint8_t *s_emote_mmap_ptr = NULL;
static size_t s_emote_mmap_size = 0;

/* -------------------------------------------------------------------------
 * Built-In Default Skin Fallback
 * ------------------------------------------------------------------------- */
static void set_builtin_default_skin(opengnd_skin_meta_t *m)
{
    memset(m, 0, sizeof(*m));
    snprintf(m->id, sizeof(m->id), "default-pixel-coder");
    snprintf(m->name, sizeof(m->name), "OpenGND Pixel Coder");
    snprintf(m->author, sizeof(m->author), "OpenGND");
    snprintf(m->license, sizeof(m->license), "CC-BY-4.0");
    snprintf(m->storage_tier, sizeof(m->storage_tier), "builtin");

    snprintf(m->palette.bg, sizeof(m->palette.bg), "#0B0F17");
    snprintf(m->palette.primary, sizeof(m->palette.primary), "#22C55E");
    snprintf(m->palette.accent, sizeof(m->palette.accent), "#38BDF8");
    snprintf(m->palette.text, sizeof(m->palette.text), "#E6EDF3");
    snprintf(m->palette.muted, sizeof(m->palette.muted), "#8B9BB4");

    snprintf(m->layout.clock_style, sizeof(m->layout.clock_style), "digital-mono");
    m->layout.clock_x = 16;
    m->layout.clock_y = 14;
    m->layout.show_seconds = true;
    m->layout.show_climate = true;
    m->layout.pet_x = 192;
    m->layout.pet_y = 64;
    m->layout.pet_width = 112;
    m->layout.pet_height = 112;

    snprintf(m->persona.name, sizeof(m->persona.name), "GND-Bot");
    snprintf(m->persona.wake_word, sizeof(m->persona.wake_word), "hey clock");
    snprintf(m->persona.voice_id, sizeof(m->persona.voice_id), "alloy");
    m->persona.speaking_rate = 1.0f;
    snprintf(m->persona.system_prompt, sizeof(m->persona.system_prompt),
             "You are OpenGND Smart Clock, a concise and witty desk AI companion.");
}

/* -------------------------------------------------------------------------
 * CORS Headers Helper (Shared Across /api/ Endpoints)
 * ------------------------------------------------------------------------- */
void opengnd_skin_set_cors_headers(httpd_req_t *req)
{
    if (!req) {
        return;
    }
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type, X-Skin-Id, X-Skin-Target");
}

/* -------------------------------------------------------------------------
 * Internal NVS Helpers (`ognd_cfg`)
 * ------------------------------------------------------------------------- */
static void skin_nvs_save_meta(const opengnd_skin_meta_t *m)
{
    nvs_handle_t h = 0;
    if (nvs_open(SKIN_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_str(h, OPENGND_NVS_KEY_SKIN_ID, m->id);
    nvs_set_str(h, OPENGND_NVS_KEY_SKIN_NAME, m->name);
    nvs_set_str(h, OPENGND_NVS_KEY_CLOCK_STYLE, m->layout.clock_style);
    nvs_set_str(h, OPENGND_NVS_KEY_SKIN_TIER, m->storage_tier);
    if (m->persona.wake_word[0] != '\0') {
        nvs_set_str(h, OPENGND_NVS_KEY_WAKE_WORD, m->persona.wake_word);
    }
    if (m->persona.voice_id[0] != '\0') {
        nvs_set_str(h, OPENGND_NVS_KEY_VOICE_ID, m->persona.voice_id);
    }
    if (m->persona.system_prompt[0] != '\0') {
        nvs_set_str(h, SKIN_NVS_KEY_SYS_PROMPT, m->persona.system_prompt);
    }
    nvs_commit(h);
    nvs_close(h);
}

static void skin_nvs_load_overrides(opengnd_skin_meta_t *m)
{
    nvs_handle_t h = 0;
    if (nvs_open(SKIN_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(m->id);
    nvs_get_str(h, OPENGND_NVS_KEY_SKIN_ID, m->id, &len);
    len = sizeof(m->name);
    nvs_get_str(h, OPENGND_NVS_KEY_SKIN_NAME, m->name, &len);
    len = sizeof(m->layout.clock_style);
    nvs_get_str(h, OPENGND_NVS_KEY_CLOCK_STYLE, m->layout.clock_style, &len);
    len = sizeof(m->storage_tier);
    nvs_get_str(h, OPENGND_NVS_KEY_SKIN_TIER, m->storage_tier, &len);
    len = sizeof(m->persona.wake_word);
    nvs_get_str(h, OPENGND_NVS_KEY_WAKE_WORD, m->persona.wake_word, &len);
    len = sizeof(m->persona.voice_id);
    nvs_get_str(h, OPENGND_NVS_KEY_VOICE_ID, m->persona.voice_id, &len);
    len = sizeof(m->persona.system_prompt);
    nvs_get_str(h, SKIN_NVS_KEY_SYS_PROMPT, m->persona.system_prompt, &len);
    nvs_close(h);
}

/* -------------------------------------------------------------------------
 * Low-Level Byte & POSIX `ustar` TAR Helpers
 * ------------------------------------------------------------------------- */
static uint16_t read_u16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static bool is_zero_block_512(const uint8_t *blk)
{
    for (size_t i = 0; i < OPENGND_GNDSKIN_BLOCK_BYTES; ++i) {
        if (blk[i] != 0) {
            return false;
        }
    }
    return true;
}

static bool parse_tar_octal(const uint8_t *field, size_t field_len, uint32_t *out_val)
{
    size_t i = 0;
    while (i < field_len && (field[i] == ' ' || field[i] == '\0')) {
        ++i;
    }
    if (i == field_len) {
        *out_val = 0;
        return true;
    }
    uint64_t val = 0;
    bool digits_seen = false;
    for (; i < field_len; ++i) {
        uint8_t c = field[i];
        if (c == '\0' || c == ' ') {
            break;
        }
        if (c < '0' || c > '7') {
            return false;
        }
        val = (val << 3) | (uint64_t)(c - '0');
        if (val > 0x7FFFFFFFULL) {
            return false;
        }
        digits_seen = true;
    }
    *out_val = (uint32_t)val;
    return digits_seen;
}

static bool verify_ustar_header(const uint8_t *hdr, char *norm_path, size_t norm_path_sz,
                                uint32_t *out_size, char *out_typeflag,
                                char *err_msg, size_t err_msg_len)
{
    /* 1. Verify POSIX `ustar` magic at offset 257 */
    if (memcmp(hdr + 257, "ustar", 5) != 0) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Missing POSIX 'ustar' magic at TAR header offset 257");
        }
        return false;
    }

    /* 2. Verify 512-byte header octal checksum at offset 148..155 */
    uint32_t expected_sum = 0;
    if (!parse_tar_octal(hdr + 148, 8, &expected_sum)) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Malformed octal header checksum at offset 148");
        }
        return false;
    }

    uint32_t unsigned_sum = 0;
    int32_t signed_sum = 0;
    for (size_t i = 0; i < OPENGND_GNDSKIN_BLOCK_BYTES; ++i) {
        uint8_t b = (i >= 148U && i < 156U) ? (uint8_t)' ' : hdr[i];
        unsigned_sum += (uint32_t)b;
        signed_sum += (int32_t)(int8_t)b;
    }
    if (expected_sum != unsigned_sum && (int32_t)expected_sum != signed_sum) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "TAR header checksum mismatch (expected %lu, computed %lu)",
                     (unsigned long)expected_sum, (unsigned long)unsigned_sum);
        }
        return false;
    }

    /* 3. Parse file size at offset 124..135 */
    if (!parse_tar_octal(hdr + 124, 12, out_size)) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Malformed octal member size in TAR header");
        }
        return false;
    }

    *out_typeflag = (hdr[156] == '\0') ? '0' : (char)hdr[156];

    /* 4. Reconstruct path from prefix (345..499) + name (0..99) and sanitize */
    char raw_name[101];
    char raw_prefix[156];
    memcpy(raw_name, hdr, 100);
    raw_name[100] = '\0';
    memcpy(raw_prefix, hdr + 345, 155);
    raw_prefix[155] = '\0';

    char combined[260];
    if (raw_prefix[0] != '\0') {
        snprintf(combined, sizeof(combined), "%s/%s", raw_prefix, raw_name);
    } else {
        snprintf(combined, sizeof(combined), "%s", raw_name);
    }

    const char *p = combined;
    while (p[0] == '.' && p[1] == '/') {
        p += 2;
    }
    while (*p == '/') {
        ++p;
    }

    if (*p == '\0' || strstr(p, "..") != NULL) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Unsafe or empty TAR member path");
        }
        return false;
    }

    snprintf(norm_path, norm_path_sz, "%s", p);
    return true;
}

static bool is_safe_skin_id(const char *id)
{
    if (!id || id[0] == '\0') {
        return false;
    }
    size_t len = strlen(id);
    if (len > 46U) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)id[i];
        if (!(isalnum(c) || c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

static bool is_valid_clock_style(const char *style)
{
    if (!style) {
        return false;
    }
    return strcmp(style, "digital-mono") == 0 ||
           strcmp(style, "flip-card") == 0 ||
           strcmp(style, "nixie-tube") == 0 ||
           strcmp(style, "minimal-rams") == 0 ||
           strcmp(style, "arcade-hud") == 0;
}

static bool str_ends_with(const char *s, const char *suffix)
{
    size_t slen = strlen(s);
    size_t xlen = strlen(suffix);
    return (slen >= xlen) && (strcmp(s + (slen - xlen), suffix) == 0);
}

/* -------------------------------------------------------------------------
 * `OGS1` Sprite & `WAVE` Audio Header Validators
 * ------------------------------------------------------------------------- */
static bool validate_ogs1_header_bytes(const char *member_path, const uint8_t *hdr16,
                                       uint32_t member_size, char *err_msg, size_t err_msg_len)
{
    if (member_size < OPENGND_OGS1_HEADER_BYTES) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Sprite '%s' shorter than 16-byte OGS1 header", member_path);
        }
        return false;
    }
    if (memcmp(hdr16, "OGS1", 4) != 0) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Sprite '%s' missing 'OGS1' magic header", member_path);
        }
        return false;
    }

    uint16_t width = read_u16_le(hdr16 + 4);
    uint16_t height = read_u16_le(hdr16 + 6);
    uint16_t frames = read_u16_le(hdr16 + 8);
    uint16_t fps = read_u16_le(hdr16 + 10);
    uint32_t payload_bytes = read_u32_le(hdr16 + 12);

    if (width == 0 || width > BOARD_LCD_H_RES || height == 0 || height > BOARD_LCD_V_RES) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Sprite '%s' dimensions %ux%u exceed 320x240",
                     member_path, (unsigned)width, (unsigned)height);
        }
        return false;
    }
    if (frames == 0 || frames > OPENGND_OGS1_MAX_FRAMES || fps == 0 || fps > OPENGND_OGS1_MAX_FPS) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Sprite '%s' invalid frames=%u or fps=%u",
                     member_path, (unsigned)frames, (unsigned)fps);
        }
        return false;
    }

    uint32_t expected_payload = (uint32_t)width * (uint32_t)height * 2U * (uint32_t)frames;
    if (payload_bytes != expected_payload || member_size != (OPENGND_OGS1_HEADER_BYTES + expected_payload)) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len,
                     "Sprite '%s' payload mismatch (hdr=%lu, expected=%lu, file=%lu)",
                     member_path, (unsigned long)payload_bytes,
                     (unsigned long)expected_payload, (unsigned long)member_size);
        }
        return false;
    }
    return true;
}

static bool validate_wav_header_bytes(const char *member_path, const uint8_t *hdr44,
                                      uint32_t member_size, char *err_msg, size_t err_msg_len)
{
    if (member_size < 44U || memcmp(hdr44, "RIFF", 4) != 0 || memcmp(hdr44 + 8, "WAVE", 4) != 0) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Audio '%s' is not a valid RIFF WAVE clip", member_path);
        }
        return false;
    }
    /* Verify standard PCM fmt chunk if located at canonical offset 12 */
    if (memcmp(hdr44 + 12, "fmt ", 4) == 0) {
        uint16_t audio_fmt = read_u16_le(hdr44 + 20);
        uint16_t channels = read_u16_le(hdr44 + 22);
        uint32_t sample_rate = read_u32_le(hdr44 + 24);
        uint16_t bits = read_u16_le(hdr44 + 34);
        if (audio_fmt != 1U || channels != 1U || sample_rate != 16000U || bits != 16U) {
            if (err_msg && err_msg_len > 0) {
                snprintf(err_msg, err_msg_len,
                         "Audio '%s' must be 16-bit PCM mono 16000Hz (got fmt=%u ch=%u sr=%lu bits=%u)",
                         member_path, (unsigned)audio_fmt, (unsigned)channels,
                         (unsigned long)sample_rate, (unsigned)bits);
            }
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------------------------
 * `manifest.json` Parser (`cJSON`)
 * ------------------------------------------------------------------------- */
static void copy_json_str(const cJSON *obj, const char *key, char *dst, size_t dst_sz, const char *fallback)
{
    const cJSON *it = obj ? cJSON_GetObjectItemCaseSensitive(obj, key) : NULL;
    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] != '\0') {
        snprintf(dst, dst_sz, "%s", it->valuestring);
    } else if (fallback) {
        snprintf(dst, dst_sz, "%s", fallback);
    }
}

static bool parse_manifest_json(const char *json_text, size_t json_len,
                                opengnd_skin_meta_t *out_meta,
                                char *err_msg, size_t err_msg_len)
{
    cJSON *root = cJSON_ParseWithLength(json_text, json_len);
    if (!root) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Malformed UTF-8 JSON in manifest.json");
        }
        return false;
    }

    opengnd_skin_meta_t m;
    set_builtin_default_skin(&m);

    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schemaVersion");
    if (!cJSON_IsString(schema) || !schema->valuestring ||
        strcmp(schema->valuestring, OPENGND_SKIN_SCHEMA_VERSION) != 0) {
        cJSON_Delete(root);
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Unsupported manifest schemaVersion (expected '1.0')");
        }
        return false;
    }

    const cJSON *sku = cJSON_GetObjectItemCaseSensitive(root, "targetSku");
    if (!cJSON_IsString(sku) || !sku->valuestring ||
        strcmp(sku->valuestring, OPENGND_SKIN_TARGET_SKU) != 0) {
        cJSON_Delete(root);
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Incompatible targetSku in manifest.json (expected 'SKU-01')");
        }
        return false;
    }

    copy_json_str(root, "id", m.id, sizeof(m.id), "");
    if (!is_safe_skin_id(m.id)) {
        cJSON_Delete(root);
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Invalid or unsafe skin id (use [a-zA-Z0-9_-], len 1..46)");
        }
        return false;
    }

    copy_json_str(root, "name", m.name, sizeof(m.name), m.id);
    copy_json_str(root, "author", m.author, sizeof(m.author), "Community");
    copy_json_str(root, "license", m.license, sizeof(m.license), "CC-BY-4.0");

    const cJSON *res = cJSON_GetObjectItemCaseSensitive(root, "resolution");
    if (cJSON_IsObject(res)) {
        const cJSON *w = cJSON_GetObjectItemCaseSensitive(res, "width");
        const cJSON *h = cJSON_GetObjectItemCaseSensitive(res, "height");
        const cJSON *pf = cJSON_GetObjectItemCaseSensitive(res, "pixelFormat");
        if ((cJSON_IsNumber(w) && w->valueint != BOARD_LCD_H_RES) ||
            (cJSON_IsNumber(h) && h->valueint != BOARD_LCD_V_RES) ||
            (cJSON_IsString(pf) && pf->valuestring && strcmp(pf->valuestring, "RGB565_BE") != 0)) {
            cJSON_Delete(root);
            if (err_msg && err_msg_len > 0) {
                snprintf(err_msg, err_msg_len, "Resolution must be 320x240 RGB565_BE for SKU-01");
            }
            return false;
        }
    }

    const cJSON *pal = cJSON_GetObjectItemCaseSensitive(root, "palette");
    if (cJSON_IsObject(pal)) {
        copy_json_str(pal, "bg", m.palette.bg, sizeof(m.palette.bg), m.palette.bg);
        copy_json_str(pal, "primary", m.palette.primary, sizeof(m.palette.primary), m.palette.primary);
        copy_json_str(pal, "accent", m.palette.accent, sizeof(m.palette.accent), m.palette.accent);
        copy_json_str(pal, "text", m.palette.text, sizeof(m.palette.text), m.palette.text);
        copy_json_str(pal, "muted", m.palette.muted, sizeof(m.palette.muted), m.palette.muted);
    }

    const cJSON *lay = cJSON_GetObjectItemCaseSensitive(root, "layout");
    if (cJSON_IsObject(lay)) {
        copy_json_str(lay, "clockStyle", m.layout.clock_style, sizeof(m.layout.clock_style), "digital-mono");
        if (!is_valid_clock_style(m.layout.clock_style)) {
            cJSON_Delete(root);
            if (err_msg && err_msg_len > 0) {
                snprintf(err_msg, err_msg_len, "Invalid layout.clockStyle enum value");
            }
            return false;
        }
        const cJSON *cx = cJSON_GetObjectItemCaseSensitive(lay, "clockX");
        const cJSON *cy = cJSON_GetObjectItemCaseSensitive(lay, "clockY");
        const cJSON *ss = cJSON_GetObjectItemCaseSensitive(lay, "showSeconds");
        const cJSON *sc = cJSON_GetObjectItemCaseSensitive(lay, "showClimate");
        const cJSON *px = cJSON_GetObjectItemCaseSensitive(lay, "petX");
        const cJSON *py = cJSON_GetObjectItemCaseSensitive(lay, "petY");
        const cJSON *pw = cJSON_GetObjectItemCaseSensitive(lay, "petWidth");
        const cJSON *ph = cJSON_GetObjectItemCaseSensitive(lay, "petHeight");
        if (cJSON_IsNumber(cx)) m.layout.clock_x = (int16_t)cx->valueint;
        if (cJSON_IsNumber(cy)) m.layout.clock_y = (int16_t)cy->valueint;
        if (cJSON_IsBool(ss))   m.layout.show_seconds = cJSON_IsTrue(ss);
        if (cJSON_IsBool(sc))   m.layout.show_climate = cJSON_IsTrue(sc);
        if (cJSON_IsNumber(px)) m.layout.pet_x = (int16_t)px->valueint;
        if (cJSON_IsNumber(py)) m.layout.pet_y = (int16_t)py->valueint;
        if (cJSON_IsNumber(pw) && pw->valueint > 0) m.layout.pet_width = (uint16_t)pw->valueint;
        if (cJSON_IsNumber(ph) && ph->valueint > 0) m.layout.pet_height = (uint16_t)ph->valueint;
    }

    const cJSON *per = cJSON_GetObjectItemCaseSensitive(root, "persona");
    if (cJSON_IsObject(per)) {
        copy_json_str(per, "name", m.persona.name, sizeof(m.persona.name), m.persona.name);
        copy_json_str(per, "wakeWord", m.persona.wake_word, sizeof(m.persona.wake_word), m.persona.wake_word);
        copy_json_str(per, "voiceId", m.persona.voice_id, sizeof(m.persona.voice_id), m.persona.voice_id);
        copy_json_str(per, "systemPrompt", m.persona.system_prompt, sizeof(m.persona.system_prompt), m.persona.system_prompt);
        const cJSON *sr = cJSON_GetObjectItemCaseSensitive(per, "speakingRate");
        if (cJSON_IsNumber(sr) && sr->valuedouble >= 0.25 && sr->valuedouble <= 4.0) {
            m.persona.speaking_rate = (float)sr->valuedouble;
        }
    }

    cJSON_Delete(root);
    if (out_meta) {
        *out_meta = m;
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Public Archive Validator (In-RAM Buffer)
 * ------------------------------------------------------------------------- */
esp_err_t opengnd_skin_runtime_validate_archive(const uint8_t *buf, size_t len,
                                                opengnd_skin_meta_t *out_meta,
                                                char *err_msg, size_t err_msg_len)
{
    if (!buf || len < 1024U || (len % OPENGND_GNDSKIN_BLOCK_BYTES) != 0) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len,
                     "Invalid .gndskin length (%u bytes): must be >= 1024 and 512-byte block aligned",
                     (unsigned)len);
        }
        return ESP_ERR_INVALID_SIZE;
    }

    bool found_manifest = false;
    uint32_t sprite_cnt = 0;
    uint32_t audio_cnt = 0;
    opengnd_skin_meta_t parsed;
    set_builtin_default_skin(&parsed);

    size_t pos = 0;
    while (pos + OPENGND_GNDSKIN_BLOCK_BYTES <= len) {
        const uint8_t *hdr = buf + pos;
        if (is_zero_block_512(hdr)) {
            /* Verify remaining padding bytes to end of archive are all 0x00 */
            for (size_t z = pos + OPENGND_GNDSKIN_BLOCK_BYTES; z < len; ++z) {
                if (buf[z] != 0) {
                    if (err_msg && err_msg_len > 0) {
                        snprintf(err_msg, err_msg_len, "Non-zero trailing byte after TAR EOF block");
                    }
                    return ESP_ERR_INVALID_CRC;
                }
            }
            break;
        }

        char member_path[256];
        uint32_t member_size = 0;
        char typeflag = '0';
        if (!verify_ustar_header(hdr, member_path, sizeof(member_path),
                                 &member_size, &typeflag, err_msg, err_msg_len)) {
            return ESP_ERR_INVALID_CRC;
        }

        pos += OPENGND_GNDSKIN_BLOCK_BYTES;
        size_t padded_member = ((size_t)member_size + 511U) & ~511U;
        if (pos + padded_member > len) {
            if (err_msg && err_msg_len > 0) {
                snprintf(err_msg, err_msg_len, "Truncated TAR member '%s' (size %lu exceeds archive)",
                         member_path, (unsigned long)member_size);
            }
            return ESP_ERR_INVALID_SIZE;
        }

        const uint8_t *payload = buf + pos;
        if (typeflag == '0') {
            if (strcmp(member_path, "manifest.json") == 0) {
                if (member_size == 0 || member_size > SKIN_MANIFEST_MAX_BYTES) {
                    if (err_msg && err_msg_len > 0) {
                        snprintf(err_msg, err_msg_len, "manifest.json size out of bounds");
                    }
                    return ESP_ERR_INVALID_SIZE;
                }
                if (!parse_manifest_json((const char *)payload, member_size, &parsed, err_msg, err_msg_len)) {
                    return ESP_ERR_INVALID_ARG;
                }
                found_manifest = true;
            } else if (strncmp(member_path, "sprites/", 8) == 0 && str_ends_with(member_path, ".rgb565")) {
                if (!validate_ogs1_header_bytes(member_path, payload, member_size, err_msg, err_msg_len)) {
                    return ESP_ERR_INVALID_ARG;
                }
                sprite_cnt++;
            } else if (strncmp(member_path, "audio/", 6) == 0 && str_ends_with(member_path, ".wav")) {
                if (!validate_wav_header_bytes(member_path, payload, member_size, err_msg, err_msg_len)) {
                    return ESP_ERR_INVALID_ARG;
                }
                audio_cnt++;
            }
        }

        pos += padded_member;
    }

    if (!found_manifest) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Missing required manifest.json in .gndskin archive");
        }
        return ESP_ERR_NOT_FOUND;
    }

    parsed.sprite_count = sprite_cnt;
    parsed.audio_count = audio_cnt;
    if (out_meta) {
        *out_meta = parsed;
    }
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * Streaming File Validator & Atomic Extractor for `/sdcard/skins/<id>/`
 * ------------------------------------------------------------------------- */
static esp_err_t validate_and_extract_sdcard_staging(const char *staging_path,
                                                     size_t total_len,
                                                     opengnd_skin_meta_t *out_meta,
                                                     char *err_msg,
                                                     size_t err_msg_len)
{
    if (total_len < 1024U || (total_len % OPENGND_GNDSKIN_BLOCK_BYTES) != 0) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Invalid .gndskin length (%u bytes)", (unsigned)total_len);
        }
        return ESP_ERR_INVALID_SIZE;
    }

    FILE *fp = fopen(staging_path, "rb");
    if (!fp) {
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Failed to reopen staging file on /sdcard");
        }
        return ESP_FAIL;
    }

    bool found_manifest = false;
    uint32_t sprite_cnt = 0;
    uint32_t audio_cnt = 0;
    opengnd_skin_meta_t parsed;
    set_builtin_default_skin(&parsed);

    uint8_t hdr[OPENGND_GNDSKIN_BLOCK_BYTES];
    size_t pos = 0;

    /* Pass 1: Validate every header, `manifest.json`, `OGS1` sprite & `WAVE` clip */
    while (pos + OPENGND_GNDSKIN_BLOCK_BYTES <= total_len) {
        if (fseek(fp, (long)pos, SEEK_SET) != 0 ||
            fread(hdr, 1, OPENGND_GNDSKIN_BLOCK_BYTES, fp) != OPENGND_GNDSKIN_BLOCK_BYTES) {
            fclose(fp);
            if (err_msg && err_msg_len > 0) {
                snprintf(err_msg, err_msg_len, "I/O read error on /sdcard staging file");
            }
            return ESP_FAIL;
        }

        if (is_zero_block_512(hdr)) {
            break;
        }

        char member_path[256];
        uint32_t member_size = 0;
        char typeflag = '0';
        if (!verify_ustar_header(hdr, member_path, sizeof(member_path),
                                 &member_size, &typeflag, err_msg, err_msg_len)) {
            fclose(fp);
            return ESP_ERR_INVALID_CRC;
        }

        pos += OPENGND_GNDSKIN_BLOCK_BYTES;
        size_t padded_member = ((size_t)member_size + 511U) & ~511U;
        if (pos + padded_member > total_len) {
            fclose(fp);
            if (err_msg && err_msg_len > 0) {
                snprintf(err_msg, err_msg_len, "Truncated TAR member '%s'", member_path);
            }
            return ESP_ERR_INVALID_SIZE;
        }

        if (typeflag == '0') {
            if (strcmp(member_path, "manifest.json") == 0) {
                if (member_size == 0 || member_size > SKIN_MANIFEST_MAX_BYTES) {
                    fclose(fp);
                    return ESP_ERR_INVALID_SIZE;
                }
                char *mjson = (char *)calloc(1, (size_t)member_size + 1U);
                if (!mjson) {
                    fclose(fp);
                    return ESP_ERR_NO_MEM;
                }
                if (fread(mjson, 1, member_size, fp) != member_size) {
                    free(mjson);
                    fclose(fp);
                    return ESP_FAIL;
                }
                bool ok = parse_manifest_json(mjson, member_size, &parsed, err_msg, err_msg_len);
                free(mjson);
                if (!ok) {
                    fclose(fp);
                    return ESP_ERR_INVALID_ARG;
                }
                found_manifest = true;
            } else if (strncmp(member_path, "sprites/", 8) == 0 && str_ends_with(member_path, ".rgb565")) {
                uint8_t ogs_hdr[OPENGND_OGS1_HEADER_BYTES];
                if (member_size < OPENGND_OGS1_HEADER_BYTES ||
                    fread(ogs_hdr, 1, OPENGND_OGS1_HEADER_BYTES, fp) != OPENGND_OGS1_HEADER_BYTES ||
                    !validate_ogs1_header_bytes(member_path, ogs_hdr, member_size, err_msg, err_msg_len)) {
                    fclose(fp);
                    return ESP_ERR_INVALID_ARG;
                }
                sprite_cnt++;
            } else if (strncmp(member_path, "audio/", 6) == 0 && str_ends_with(member_path, ".wav")) {
                uint8_t wav_hdr[44];
                if (member_size < 44U ||
                    fread(wav_hdr, 1, 44U, fp) != 44U ||
                    !validate_wav_header_bytes(member_path, wav_hdr, member_size, err_msg, err_msg_len)) {
                    fclose(fp);
                    return ESP_ERR_INVALID_ARG;
                }
                audio_cnt++;
            }
        }
        pos += padded_member;
    }

    if (!found_manifest) {
        fclose(fp);
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Missing manifest.json in .gndskin archive");
        }
        return ESP_ERR_NOT_FOUND;
    }

    /* Pass 2: Extract validated members into `/sdcard/skins/<id>/` & commit archive */
    char skin_dir[128];
    char sprites_dir[160];
    char audio_dir[160];
    snprintf(skin_dir, sizeof(skin_dir), "/sdcard/skins/%s", parsed.id);
    snprintf(sprites_dir, sizeof(sprites_dir), "%s/sprites", skin_dir);
    snprintf(audio_dir, sizeof(audio_dir), "%s/audio", skin_dir);
    mkdir("/sdcard/skins", 0755);
    mkdir(skin_dir, 0755);
    mkdir(sprites_dir, 0755);
    mkdir(audio_dir, 0755);

    uint8_t *copy_buf = (uint8_t *)malloc(SKIN_STREAM_CHUNK);
    if (!copy_buf) {
        fclose(fp);
        return ESP_ERR_NO_MEM;
    }

    pos = 0;
    while (pos + OPENGND_GNDSKIN_BLOCK_BYTES <= total_len) {
        if (fseek(fp, (long)pos, SEEK_SET) != 0 ||
            fread(hdr, 1, OPENGND_GNDSKIN_BLOCK_BYTES, fp) != OPENGND_GNDSKIN_BLOCK_BYTES ||
            is_zero_block_512(hdr)) {
            break;
        }

        char member_path[256];
        uint32_t member_size = 0;
        char typeflag = '0';
        if (!verify_ustar_header(hdr, member_path, sizeof(member_path), &member_size, &typeflag, NULL, 0)) {
            break;
        }
        pos += OPENGND_GNDSKIN_BLOCK_BYTES;

        if (typeflag == '0' &&
            (strcmp(member_path, "manifest.json") == 0 ||
             strncmp(member_path, "sprites/", 8) == 0 ||
             strncmp(member_path, "audio/", 6) == 0)) {
            char final_file[384];
            char part_file[400];
            snprintf(final_file, sizeof(final_file), "%s/%s", skin_dir, member_path);
            snprintf(part_file, sizeof(part_file), "%s.part", final_file);

            FILE *out = fopen(part_file, "wb");
            if (out) {
                uint32_t left = member_size;
                bool write_ok = true;
                while (left > 0) {
                    size_t chunk = left < SKIN_STREAM_CHUNK ? left : SKIN_STREAM_CHUNK;
                    if (fread(copy_buf, 1, chunk, fp) != chunk ||
                        fwrite(copy_buf, 1, chunk, out) != chunk) {
                        write_ok = false;
                        break;
                    }
                    left -= (uint32_t)chunk;
                }
                fclose(out);
                if (write_ok) {
                    unlink(final_file); /* Required on ESP-IDF FatFs prior to rename */
                    rename(part_file, final_file);
                } else {
                    unlink(part_file);
                }
            }
        }
        pos += ((size_t)member_size + 511U) & ~511U;
    }

    free(copy_buf);
    fclose(fp);

    char pack_dst[192];
    snprintf(pack_dst, sizeof(pack_dst), "%s/pack.gndskin", skin_dir);
    unlink(pack_dst);
    if (rename(staging_path, pack_dst) != 0) {
        unlink(staging_path);
        if (err_msg && err_msg_len > 0) {
            snprintf(err_msg, err_msg_len, "Failed to atomically commit pack.gndskin on /sdcard");
        }
        return ESP_FAIL;
    }

    snprintf(parsed.storage_tier, sizeof(parsed.storage_tier), "sdcard");
    parsed.sprite_count = sprite_cnt;
    parsed.audio_count = audio_cnt;
    *out_meta = parsed;
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * `emote_gen` (`0xF00000`, 1 MB) Memory-Map Helper & Zero-Copy Lookup
 * ------------------------------------------------------------------------- */
static esp_err_t remmap_emote_gen_partition(size_t map_bytes, opengnd_skin_meta_t *out_meta)
{
    const esp_partition_t *emote_part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "emote_gen");
    if (!emote_part) {
        return ESP_ERR_NOT_FOUND;
    }

    if (s_emote_mmap_handle != 0) {
        esp_partition_munmap(s_emote_mmap_handle);
        s_emote_mmap_handle = 0;
        s_emote_mmap_ptr = NULL;
        s_emote_mmap_size = 0;
    }

    size_t len = (map_bytes > 0 && map_bytes <= emote_part->size) ? map_bytes : emote_part->size;
    const void *mapped = NULL;
    esp_partition_mmap_handle_t handle = 0;
    esp_err_t err = esp_partition_mmap(emote_part, 0, len, ESP_PARTITION_MMAP_DATA, &mapped, &handle);
    if (err != ESP_OK || !mapped) {
        return (err != ESP_OK) ? err : ESP_FAIL;
    }

    /* Check if `emote_gen` holds a POSIX `ustar` `.gndskin` archive */
    const uint8_t *bytes = (const uint8_t *)mapped;
    if (len >= 1024U && memcmp(bytes + 257, "ustar", 5) == 0) {
        opengnd_skin_meta_t meta;
        if (opengnd_skin_runtime_validate_archive(bytes, len, &meta, NULL, 0) == ESP_OK) {
            snprintf(meta.storage_tier, sizeof(meta.storage_tier), "flash_emote_gen");
            s_emote_mmap_handle = handle;
            s_emote_mmap_ptr = bytes;
            s_emote_mmap_size = len;
            if (out_meta) {
                *out_meta = meta;
            }
            return ESP_OK;
        }
    }

    esp_partition_munmap(handle);
    return ESP_ERR_NOT_FOUND;
}

esp_err_t opengnd_skin_runtime_find_mmap_member(const char *member_path,
                                                const uint8_t **out_data,
                                                size_t *out_len)
{
    if (!member_path || !out_data || !out_len) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_emote_mmap_ptr || s_emote_mmap_size < 1024U) {
        return ESP_ERR_NOT_FOUND;
    }

    size_t pos = 0;
    while (pos + OPENGND_GNDSKIN_BLOCK_BYTES <= s_emote_mmap_size) {
        const uint8_t *hdr = s_emote_mmap_ptr + pos;
        if (is_zero_block_512(hdr)) {
            break;
        }
        char cur_path[256];
        uint32_t cur_size = 0;
        char tf = '0';
        if (!verify_ustar_header(hdr, cur_path, sizeof(cur_path), &cur_size, &tf, NULL, 0)) {
            break;
        }
        pos += OPENGND_GNDSKIN_BLOCK_BYTES;
        size_t padded = ((size_t)cur_size + 511U) & ~511U;
        if (pos + padded > s_emote_mmap_size) {
            break;
        }
        if (tf == '0' && strcmp(cur_path, member_path) == 0) {
            *out_data = s_emote_mmap_ptr + pos;
            *out_len = (size_t)cur_size;
            return ESP_OK;
        }
        pos += padded;
    }
    return ESP_ERR_NOT_FOUND;
}

/* -------------------------------------------------------------------------
 * Lifecycle, State Access & Listener Notification
 * ------------------------------------------------------------------------- */
static void notify_skin_listeners(const opengnd_skin_meta_t *snapshot)
{
    for (size_t i = 0; i < s_listener_count; ++i) {
        if (s_listeners[i]) {
            s_listeners[i](snapshot);
        }
    }
}

esp_err_t opengnd_skin_runtime_subscribe(opengnd_skin_reload_cb_t on_reload)
{
    if (!on_reload) {
        return ESP_OK;
    }
    for (size_t i = 0; i < s_listener_count; ++i) {
        if (s_listeners[i] == on_reload) {
            return ESP_OK;
        }
    }
    if (s_listener_count >= SKIN_MAX_LISTENERS) {
        return ESP_ERR_NO_MEM;
    }
    s_listeners[s_listener_count++] = on_reload;
    return ESP_OK;
}

esp_err_t opengnd_skin_runtime_init(opengnd_skin_reload_cb_t on_reload)
{
    if (!s_skin_lock) {
        s_skin_lock = xSemaphoreCreateMutex();
    }
    if (on_reload) {
        opengnd_skin_runtime_subscribe(on_reload);
    }
    if (s_initialized) {
        return ESP_OK;
    }

    opengnd_skin_meta_t restored;
    set_builtin_default_skin(&restored);
    skin_nvs_load_overrides(&restored);

    /* Try restoring full manifest from `/sdcard/skins/<id>/manifest.json` or `emote_gen` */
    bool loaded_full = false;
    if (strcmp(restored.storage_tier, "sdcard") == 0 && is_safe_skin_id(restored.id)) {
        char mpath[160];
        snprintf(mpath, sizeof(mpath), "/sdcard/skins/%s/manifest.json", restored.id);
        FILE *fp = fopen(mpath, "rb");
        if (fp) {
            fseek(fp, 0, SEEK_END);
            long fsz = ftell(fp);
            fseek(fp, 0, SEEK_SET);
            if (fsz > 0 && (size_t)fsz <= SKIN_MANIFEST_MAX_BYTES) {
                char *jbuf = (char *)calloc(1, (size_t)fsz + 1U);
                if (jbuf) {
                    if (fread(jbuf, 1, (size_t)fsz, fp) == (size_t)fsz &&
                        parse_manifest_json(jbuf, (size_t)fsz, &restored, NULL, 0)) {
                        snprintf(restored.storage_tier, sizeof(restored.storage_tier), "sdcard");
                        loaded_full = true;
                    }
                    free(jbuf);
                }
            }
            fclose(fp);
        }
    }

    if (!loaded_full) {
        opengnd_skin_meta_t mmap_meta;
        if (remmap_emote_gen_partition(0, &mmap_meta) == ESP_OK) {
            restored = mmap_meta;
        }
    }

    if (s_skin_lock) {
        xSemaphoreTake(s_skin_lock, portMAX_DELAY);
    }
    s_active_skin = restored;
    s_initialized = true;
    if (s_skin_lock) {
        xSemaphoreGive(s_skin_lock);
    }

    ESP_LOGI(TAG, "Skin Runtime ready: active='%s' (style=%s, tier=%s)",
             restored.id, restored.layout.clock_style, restored.storage_tier);
    return ESP_OK;
}

esp_err_t opengnd_skin_runtime_get_active(opengnd_skin_meta_t *out_meta)
{
    if (!out_meta) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        opengnd_skin_runtime_init(NULL);
    }
    if (s_skin_lock) {
        xSemaphoreTake(s_skin_lock, portMAX_DELAY);
    }
    *out_meta = s_active_skin;
    if (s_skin_lock) {
        xSemaphoreGive(s_skin_lock);
    }
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * HTTP Route Handlers (`/api/v1/skin/current` & `/api/v1/skin/upload`)
 * ------------------------------------------------------------------------- */
static esp_err_t skin_send_json_err(httpd_req_t *req, const char *status, const char *message)
{
    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", message ? message : "Skin error");
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (s) {
        httpd_resp_send(req, s, HTTPD_RESP_USE_STRLEN);
        free(s);
    } else {
        httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
    }
    return ESP_OK;
}

static esp_err_t skin_options_handler(httpd_req_t *req)
{
    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* GET /api/v1/skin/current */
static esp_err_t skin_current_get_handler(httpd_req_t *req)
{
    opengnd_skin_meta_t cur;
    opengnd_skin_runtime_get_active(&cur);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);

    cJSON *sk = cJSON_CreateObject();
    cJSON_AddStringToObject(sk, "id", cur.id);
    cJSON_AddStringToObject(sk, "name", cur.name);
    cJSON_AddStringToObject(sk, "author", cur.author);
    cJSON_AddStringToObject(sk, "license", cur.license);
    cJSON_AddStringToObject(sk, "clockStyle", cur.layout.clock_style);
    cJSON_AddStringToObject(sk, "storage_tier", cur.storage_tier);

    cJSON *pal = cJSON_CreateObject();
    cJSON_AddStringToObject(pal, "bg", cur.palette.bg);
    cJSON_AddStringToObject(pal, "primary", cur.palette.primary);
    cJSON_AddStringToObject(pal, "accent", cur.palette.accent);
    cJSON_AddStringToObject(pal, "text", cur.palette.text);
    cJSON_AddStringToObject(pal, "muted", cur.palette.muted);
    cJSON_AddItemToObject(sk, "palette", pal);

    cJSON *per = cJSON_CreateObject();
    cJSON_AddStringToObject(per, "name", cur.persona.name);
    cJSON_AddStringToObject(per, "wakeWord", cur.persona.wake_word);
    cJSON_AddStringToObject(per, "voiceId", cur.persona.voice_id);
    cJSON_AddNumberToObject(per, "speakingRate", (double)cur.persona.speaking_rate);
    cJSON_AddStringToObject(per, "systemPrompt", cur.persona.system_prompt);
    cJSON_AddItemToObject(sk, "persona", per);

    cJSON_AddItemToObject(root, "active_skin", sk);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) {
        return skin_send_json_err(req, "500 Internal Server Error", "JSON allocation failed");
    }

    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    free(out);
    return res;
}

static bool is_sdcard_writable(void)
{
    struct stat st;
    if (stat("/sdcard", &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    if (mkdir("/sdcard/skins", 0755) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

/* POST /api/v1/skin/upload */
static esp_err_t skin_upload_post_handler(httpd_req_t *req)
{
    if (s_upload_busy) {
        return skin_send_json_err(req, "409 Conflict", "Another skin upload is currently in progress");
    }
    if (req->content_len < 1024U || (req->content_len % OPENGND_GNDSKIN_BLOCK_BYTES) != 0) {
        return skin_send_json_err(req, "400 Bad Request",
                                  "Invalid .gndskin payload size (must be >= 1024B and 512-byte TAR block aligned)");
    }

    char target_hdr[32] = {0};
    httpd_req_get_hdr_value_str(req, "X-Skin-Target", target_hdr, sizeof(target_hdr));
    bool force_flash = (strcmp(target_hdr, "flash_emote_gen") == 0);
    bool use_sdcard = (!force_flash) && is_sdcard_writable();

    s_upload_busy = true;
    opengnd_skin_meta_t activated;
    char err_msg[160] = {0};
    size_t bytes_written = 0;

    if (use_sdcard) {
        const char *staging_path = "/sdcard/skins/.staging.part";
        unlink(staging_path);
        FILE *fp = fopen(staging_path, "wb");
        if (!fp) {
            s_upload_busy = false;
            return skin_send_json_err(req, "500 Internal Server Error", "Failed to open /sdcard staging file");
        }

        char *chunk = (char *)malloc(SKIN_STREAM_CHUNK);
        if (!chunk) {
            fclose(fp);
            unlink(staging_path);
            s_upload_busy = false;
            return skin_send_json_err(req, "500 Internal Server Error", "Out of memory");
        }

        size_t remaining = req->content_len;
        while (remaining > 0) {
            size_t to_read = remaining < SKIN_STREAM_CHUNK ? remaining : SKIN_STREAM_CHUNK;
            int r = httpd_req_recv(req, chunk, to_read);
            if (r <= 0) {
                if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                    continue;
                }
                free(chunk);
                fclose(fp);
                unlink(staging_path);
                s_upload_busy = false;
                return ESP_FAIL;
            }
            if (fwrite(chunk, 1, (size_t)r, fp) != (size_t)r) {
                free(chunk);
                fclose(fp);
                unlink(staging_path);
                s_upload_busy = false;
                return skin_send_json_err(req, "500 Internal Server Error", "SD card write failed");
            }
            bytes_written += (size_t)r;
            remaining -= (size_t)r;
        }
        free(chunk);
        fclose(fp);

        esp_err_t verr = validate_and_extract_sdcard_staging(
            staging_path, bytes_written, &activated, err_msg, sizeof(err_msg));
        if (verr != ESP_OK) {
            unlink(staging_path);
            s_upload_busy = false;
            return skin_send_json_err(req, "400 Bad Request",
                                      err_msg[0] ? err_msg : "Invalid .gndskin archive");
        }
    } else {
        /* Flash `emote_gen` (`0xF00000`, <= 1,024 KB) tier */
        const esp_partition_t *emote_part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "emote_gen");
        if (!emote_part) {
            s_upload_busy = false;
            return skin_send_json_err(req, "404 Not Found", "Partition 'emote_gen' not found");
        }
        if (req->content_len > emote_part->size || req->content_len > OPENGND_EMOTE_GEN_MAX_BYTES) {
            s_upload_busy = false;
            return skin_send_json_err(req, "413 Payload Too Large",
                                      "Skin pack exceeds 1024 KB emote_gen Flash limit (insert MicroSD for larger packs)");
        }

        size_t padded_len = (req->content_len + (OPENGND_GNDSKIN_ALIGN_BYTES - 1U)) &
                            ~(OPENGND_GNDSKIN_ALIGN_BYTES - 1U);
        if (padded_len > emote_part->size) {
            padded_len = emote_part->size;
        }

        /* Buffer in 8MB Octal PSRAM / heap to validate 100% BEFORE erasing Flash! */
        uint8_t *archive_buf = (uint8_t *)calloc(1, padded_len);
        if (!archive_buf) {
            s_upload_busy = false;
            return skin_send_json_err(req, "500 Internal Server Error", "Insufficient PSRAM/heap for skin buffer");
        }

        size_t remaining = req->content_len;
        while (remaining > 0) {
            size_t to_read = remaining < SKIN_STREAM_CHUNK ? remaining : SKIN_STREAM_CHUNK;
            int r = httpd_req_recv(req, (char *)(archive_buf + bytes_written), to_read);
            if (r <= 0) {
                if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                    continue;
                }
                free(archive_buf);
                s_upload_busy = false;
                return ESP_FAIL;
            }
            bytes_written += (size_t)r;
            remaining -= (size_t)r;
        }

        esp_err_t verr = opengnd_skin_runtime_validate_archive(
            archive_buf, bytes_written, &activated, err_msg, sizeof(err_msg));
        if (verr != ESP_OK) {
            free(archive_buf);
            s_upload_busy = false;
            return skin_send_json_err(req, "400 Bad Request",
                                      err_msg[0] ? err_msg : "Corrupt or invalid .gndskin archive");
        }

        /* Unmap previous `emote_gen` XIP mapping prior to flash erase */
        if (s_emote_mmap_handle != 0) {
            esp_partition_munmap(s_emote_mmap_handle);
            s_emote_mmap_handle = 0;
            s_emote_mmap_ptr = NULL;
            s_emote_mmap_size = 0;
        }

        esp_err_t f_err = esp_partition_erase_range(emote_part, 0, padded_len);
        if (f_err == ESP_OK) {
            f_err = esp_partition_write(emote_part, 0, archive_buf, padded_len);
        }
        free(archive_buf);
        if (f_err != ESP_OK) {
            s_upload_busy = false;
            return skin_send_json_err(req, "500 Internal Server Error", "Flash erase/write failed on emote_gen");
        }

        /* Re-map `emote_gen` via `esp_partition_mmap` for immediate zero-copy XIP access */
        const void *mapped = NULL;
        esp_partition_mmap_handle_t handle = 0;
        if (esp_partition_mmap(emote_part, 0, padded_len, ESP_PARTITION_MMAP_DATA, &mapped, &handle) == ESP_OK) {
            s_emote_mmap_handle = handle;
            s_emote_mmap_ptr = (const uint8_t *)mapped;
            s_emote_mmap_size = padded_len;
        }
        snprintf(activated.storage_tier, sizeof(activated.storage_tier), "flash_emote_gen");
        bytes_written = padded_len;
    }

    /* Persist `id`, `clockStyle`, `persona.systemPrompt` & `persona.wakeWord` to NVS `"ognd_cfg"` */
    skin_nvs_save_meta(&activated);

    if (s_skin_lock) {
        xSemaphoreTake(s_skin_lock, portMAX_DELAY);
    }
    s_active_skin = activated;
    if (s_skin_lock) {
        xSemaphoreGive(s_skin_lock);
    }

    s_upload_busy = false;

    /* Fire live zero-reboot hot-reload callbacks */
    ESP_LOGI(TAG, "Hot-reloaded .gndskin '%s' (%u bytes -> %s, clockStyle=%s)",
             activated.id, (unsigned)bytes_written, activated.storage_tier, activated.layout.clock_style);
    notify_skin_listeners(&activated);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "skin_id", activated.id);
    cJSON_AddStringToObject(resp, "storage_tier", activated.storage_tier);
    cJSON_AddNumberToObject(resp, "bytes_written", (double)bytes_written);
    char *json_out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);

    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    if (json_out) {
        httpd_resp_send(req, json_out, HTTPD_RESP_USE_STRLEN);
        free(json_out);
    } else {
        httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    }
    return ESP_OK;
}

esp_err_t opengnd_skin_runtime_register_httpd(httpd_handle_t server)
{
    if (!server) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        opengnd_skin_runtime_init(NULL);
    }

    const httpd_uri_t routes[] = {
        {.uri = "/api/v1/skin/current", .method = HTTP_GET,     .handler = skin_current_get_handler, .user_ctx = NULL},
        {.uri = "/api/v1/skin/current", .method = HTTP_OPTIONS, .handler = skin_options_handler,     .user_ctx = NULL},
        {.uri = "/api/v1/skin/upload",  .method = HTTP_POST,    .handler = skin_upload_post_handler, .user_ctx = NULL},
        {.uri = "/api/v1/skin/upload",  .method = HTTP_OPTIONS, .handler = skin_options_handler,     .user_ctx = NULL},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        httpd_register_uri_handler(server, &routes[i]);
    }
    return ESP_OK;
}
