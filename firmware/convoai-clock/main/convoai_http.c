/**
 * @file convoai_http.c
 * @brief Port-80 REST API Handlers for ConvoAI Clock
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "convoai_http.h"
#include "convoai_local_lan.h"
#include "convoai_local_talk.h"
#include "convoai_tasks.h"
#include "convoai_storage.h"
#include "convoai_audio.h"
#include "convoai_cloud.h"
#include "convoai_config.h"
#include "opengnd_board_power.h"
#include "opengnd_lcd_hil.h"
#include "opengnd_skin_runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"

static const char *TAG = "convoai_http";

#define MAX_JSON_BODY_BYTES     8192U

static convoai_http_dirty_cb_t s_on_dirty = NULL;

static void delayed_reboot_cb(void *arg)
{
    (void)arg;
    opengnd_power_soft_reboot();
}

static void schedule_soft_reboot_ms(uint32_t delay_ms)
{
    esp_timer_handle_t timer = NULL;
    const esp_timer_create_args_t args = {
        .callback = &delayed_reboot_cb,
        .name = "ca_reboot",
    };
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, (uint64_t)delay_ms * 1000ULL);
    }
}

static esp_err_t send_json_err(httpd_req_t *req, const char *status, const char *msg)
{
    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg ? msg : "Bad request");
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

static esp_err_t send_cjson(httpd_req_t *req, cJSON *root)
{
    char *s = root ? cJSON_PrintUnformatted(root) : NULL;
    if (root) cJSON_Delete(root);
    if (!s) {
        return send_json_err(req, "500 Internal Server Error", "Out of memory");
    }
    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, s, HTTPD_RESP_USE_STRLEN);
    free(s);
    return err;
}

static cJSON *recv_json_body(httpd_req_t *req, bool allow_empty)
{
    if (!req) return NULL;
    if (req->content_len == 0) {
        return allow_empty ? cJSON_CreateObject() : NULL;
    }
    if (req->content_len > MAX_JSON_BODY_BYTES) {
        return NULL;
    }
    char *buf = (char *)calloc(1, req->content_len + 1U);
    if (!buf) return NULL;

    size_t got = 0U;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            free(buf);
            return NULL;
        }
        got += (size_t)r;
    }
    cJSON *parsed = cJSON_ParseWithLength(buf, got);
    free(buf);
    return parsed;
}

/* GET /api/v1/device/config */
static esp_err_t device_config_get_handler(httpd_req_t *req)
{
    cJSON *root = convoai_config_to_cjson();
    if (!root) {
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }
    return send_cjson(req, root);
}

/* POST /api/v1/device/config */
static esp_err_t device_config_post_handler(httpd_req_t *req)
{
    cJSON *json = recv_json_body(req, false);
    if (!json) {
        return send_json_err(req, "400 Bad Request", "Invalid JSON body");
    }

    bool reboot = false;
    bool cloud_reconn = false;
    convoai_config_apply_cjson(json, true, &reboot, &cloud_reconn);
    cJSON_Delete(json);

    convoai_config_t cfg;
    convoai_config_get_snapshot(&cfg);
    convoai_audio_set_output_config(cfg.volume, cfg.muted);

    if (cloud_reconn) {
        convoai_cloud_reconnect_push_ws();
    }
    if (s_on_dirty) {
        s_on_dirty();
    }
    if (reboot) {
        schedule_soft_reboot_ms(450U);
    }

    cJSON *resp = convoai_config_to_cjson();
    if (!resp) {
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "rebooting", reboot);
    return send_cjson(req, resp);
}

/* POST /api/v1/device/audio-test */
static esp_err_t device_audio_test_post_handler(httpd_req_t *req)
{
    cJSON *json = recv_json_body(req, true);
    if (!json) {
        return send_json_err(req, "400 Bad Request", "Invalid JSON body");
    }

    const cJSON *j_kind = cJSON_GetObjectItemCaseSensitive(json, "kind");
    const char *kind = cJSON_IsString(j_kind) ? j_kind->valuestring : "test";

    convoai_chime_t ch = CONVOAI_CHIME_TEST;
    if (strcasecmp(kind, "connect") == 0) ch = CONVOAI_CHIME_CONNECT;
    else if (strcasecmp(kind, "hangup") == 0) ch = CONVOAI_CHIME_HANGUP;
    else if (strcasecmp(kind, "intercom") == 0) ch = CONVOAI_CHIME_INTERCOM;
    else if (strcasecmp(kind, "error") == 0) ch = CONVOAI_CHIME_ERROR;

    convoai_audio_play_chime(ch);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "kind", kind);
    cJSON_AddBoolToObject(resp, "dac_ready", convoai_audio_is_dac_ready());
    cJSON_AddBoolToObject(resp, "mic_ready", convoai_audio_is_mic_ready());
    cJSON_Delete(json);
    return send_cjson(req, resp);
}

/* GET /api/v1/convoai/state */
static esp_err_t convoai_state_get_handler(httpd_req_t *req)
{
    convoai_config_t cfg;
    convoai_config_get_snapshot(&cfg);

    convoai_runtime_snapshot_t rt;
    convoai_cloud_get_snapshot(&rt);

    uint8_t mic_vu = 0U;
    uint8_t spk_vu = 0U;
    convoai_audio_get_vu(&mic_vu, &spk_vu);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "fw_variant", CONVOAI_FW_VARIANT);
    cJSON_AddStringToObject(resp, "fw_version", CONVOAI_FW_VERSION);
    const bool desktop_turn = convoai_local_talk_view(NULL) != LOCAL_TALK_IDLE;
    cJSON_AddStringToObject(resp, "ui_state", desktop_turn ? "CONVOAI_LOCAL_TALK" : convoai_ui_state_str(rt.ui_state));
    cJSON_AddStringToObject(resp, "transport", desktop_turn
                            ? (convoai_local_talk_transport() == LOCAL_TALK_LAN ? "lan_local" : "usb_local")
                            : convoai_transport_str(rt.transport));
    cJSON_AddStringToObject(resp, "agora_state", (rt.agora_connected ? "connected" : "idle"));
    cJSON_AddBoolToObject(resp, "agora_connected", rt.agora_connected);
    cJSON_AddBoolToObject(resp, "agora_remote_joined", rt.agora_remote_joined);
    cJSON_AddBoolToObject(resp, "ws_push_connected", rt.ws_push_connected);
    cJSON_AddBoolToObject(resp, "station_connected", rt.station_connected);
    cJSON_AddBoolToObject(resp, "task_image_waiting", convoai_tasks_image_waiting());
    cJSON_AddNumberToObject(resp, "session_http_status", rt.session_http_status);
    cJSON_AddStringToObject(resp, "live_persona_id", cfg.live_persona_id);
    cJSON_AddStringToObject(resp, "local_talk_role", convoai_persona_wire_id(cfg.live_persona_id));
    cJSON_AddStringToObject(resp, "role_display_name", cfg.role_display_name);
    char device_mac[18];
    convoai_format_device_mac_colon(device_mac, sizeof(device_mac));
    cJSON_AddStringToObject(resp, "device_mac", device_mac);
    convoai_local_talk_add_lan_status(resp);
    char wifi_ip[16] = {0};
    esp_netif_t *station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (convoai_cloud_network_ready() && station && esp_netif_get_ip_info(station, &ip) == ESP_OK) {
        snprintf(wifi_ip, sizeof(wifi_ip), IPSTR, IP2STR(&ip.ip));
    }
    cJSON_AddStringToObject(resp, "wifi_ip", wifi_ip);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    cJSON_AddStringToObject(resp, "session_id", rt.session_id);
    cJSON_AddStringToObject(resp, "channel_name", rt.channel_name);
    cJSON_AddNumberToObject(resp, "call_elapsed_s", (double)rt.call_elapsed_s);
    cJSON_AddNumberToObject(resp, "mic_vu_pct", convoai_local_talk_view(NULL) == LOCAL_TALK_IDLE ? (double)mic_vu : 0.0);
    cJSON_AddNumberToObject(resp, "spk_vu_pct", (double)spk_vu);
    cJSON_AddBoolToObject(resp, "mic_muted", convoai_audio_is_mic_muted());
    cJSON_AddBoolToObject(resp, "spk_muted", cfg.muted);
    cJSON_AddNumberToObject(resp, "volume", (double)cfg.volume);
    cJSON_AddBoolToObject(resp, "device_paired", cfg.device_token[0] != '\0');
    cJSON_AddBoolToObject(resp, "has_agora_license", false);
    cJSON_AddStringToObject(resp, "cloud_base_url", cfg.cloud_base_url);
    cJSON_AddStringToObject(resp, "ui_lang", cfg.ui_lang_raw[0] ? cfg.ui_lang_raw : ognd_lang_to_str(cfg.ui_lang));
    cJSON_AddStringToObject(resp, "status_note", rt.status_note);
    cJSON_AddStringToObject(resp, "live_caption", rt.live_caption);
    cJSON_AddNumberToObject(resp, "rtc_err_code", 0);
    cJSON_AddStringToObject(resp, "rtc_err_msg", "");
    convoai_storage_add_status_json(resp);

    opengnd_hil_probe_t probe;
    opengnd_lcd_hil_get_probe(&probe);
    cJSON_AddBoolToObject(resp, "env_valid", probe.env_valid);
    cJSON_AddNumberToObject(resp, "temp_c", (double)probe.temp_c);
    cJSON_AddNumberToObject(resp, "rh_pct", (double)probe.rh_pct);

    cJSON *plist = cJSON_CreateArray();
    for (int i = 0; i < CONVOAI_LIVE_PERSONA_COUNT; ++i) {
        const convoai_persona_def_t *p = convoai_persona_get(i);
        cJSON *po = cJSON_CreateObject();
        cJSON_AddStringToObject(po, "id", p->id);
        cJSON_AddStringToObject(po, "source", "desktop");
        cJSON_AddStringToObject(po, "avatar_id", p->avatar_id);
        cJSON_AddStringToObject(po, "title", convoai_persona_localized_title(p, cfg.ui_lang));
        cJSON_AddItemToArray(plist, po);
    }
    cJSON_AddItemToObject(resp, "personas", plist);

    return send_cjson(req, resp);
}

/* POST /api/v1/convoai/start */
static esp_err_t convoai_start_post_handler(httpd_req_t *req)
{
    cJSON_Delete(recv_json_body(req, true));
    convoai_local_talk_start();
    return convoai_state_get_handler(req);
}

/* POST /api/v1/convoai/stop */
static esp_err_t convoai_stop_post_handler(httpd_req_t *req)
{
    convoai_local_talk_cancel();
    if (convoai_cloud_call_active()) convoai_cloud_stop_session();
    return convoai_state_get_handler(req);
}

/* POST /api/v1/convoai/intercom */
static esp_err_t convoai_intercom_post_handler(httpd_req_t *req)
{
    cJSON *json = recv_json_body(req, false);
    if (!json) {
        return send_json_err(req, "400 Bad Request", "Invalid JSON body");
    }
    const cJSON *jt = cJSON_GetObjectItemCaseSensitive(json, "title");
    const cJSON *jb = cJSON_GetObjectItemCaseSensitive(json, "text");
    if (!cJSON_IsString(jb)) jb = cJSON_GetObjectItemCaseSensitive(json, "message");
    const char *title = cJSON_IsString(jt) ? jt->valuestring : "Local Intercom";
    const char *body = cJSON_IsString(jb) ? jb->valuestring : "";
    convoai_cloud_push_local_intercom(title, body, true);
    cJSON_Delete(json);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_cjson(req, resp);
}

/* GET /api/v1/recordings */
static esp_err_t recordings_list_get_handler(httpd_req_t *req)
{
    return send_cjson(req, convoai_rec_list_json());
}

/* POST /api/v1/recordings/start */
static esp_err_t recordings_start_post_handler(httpd_req_t *req)
{
    cJSON_Delete(recv_json_body(req, true));
    char name[48] = {0};
    esp_err_t err = convoai_rec_start(name, sizeof(name));
    if (err != ESP_OK) {
        return send_json_err(req, err == ESP_ERR_NOT_FOUND ? "409 Conflict" : "500 Internal Server Error",
                             err == ESP_ERR_NOT_FOUND ? "TF card not mounted" : "Failed to start recording");
    }
    if (s_on_dirty) s_on_dirty();
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "name", name);
    return send_cjson(req, resp);
}

/* POST /api/v1/recordings/stop */
static esp_err_t recordings_stop_post_handler(httpd_req_t *req)
{
    cJSON_Delete(recv_json_body(req, true));
    (void)convoai_rec_stop();
    if (s_on_dirty) s_on_dirty();
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_cjson(req, resp);
}

/* GET /api/v1/recordings/download?name=REC_...ognd -> streams 16kHz 16-bit Mono PCM WAV */
static esp_err_t recordings_download_get_handler(httpd_req_t *req)
{
    char query[96] = {0};
    char name[48] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK
        || httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
        return send_json_err(req, "400 Bad Request", "Missing ?name= parameter");
    }
    char path[128] = {0};
    uint32_t total_samples = 0U, total_blocks = 0U;
    if (!convoai_rec_resolve_path(name, path, sizeof(path))
        || !convoai_rec_inspect_wav_stream(path, &total_samples, &total_blocks)) {
        return send_json_err(req, "404 Not Found", "Recording not found");
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) return send_json_err(req, "500 Internal Server Error", "Failed opening recording");
    fseek(fp, 32L, SEEK_SET);

    uint32_t pcm_bytes = total_samples * 2U;
    uint32_t riff_size = 36U + pcm_bytes;
    uint8_t wav_hdr[44] = {
        'R','I','F','F',
        (uint8_t)(riff_size & 0xFFU), (uint8_t)((riff_size >> 8U) & 0xFFU),
        (uint8_t)((riff_size >> 16U) & 0xFFU), (uint8_t)((riff_size >> 24U) & 0xFFU),
        'W','A','V','E','f','m','t',' ',
        16,0,0,0, 1,0, 1,0,
        0x80,0x3E,0x00,0x00, /* 16000 Hz */
        0x00,0x7D,0x00,0x00, /* 32000 B/s */
        2,0, 16,0,
        'd','a','t','a',
        (uint8_t)(pcm_bytes & 0xFFU), (uint8_t)((pcm_bytes >> 8U) & 0xFFU),
        (uint8_t)((pcm_bytes >> 16U) & 0xFFU), (uint8_t)((pcm_bytes >> 24U) & 0xFFU),
    };

    wifi_ps_type_t prev_ps = WIFI_PS_MIN_MODEM;
    bool ps_boosted = (esp_wifi_get_ps(&prev_ps) == ESP_OK && prev_ps != WIFI_PS_NONE);
    if (ps_boosted) {
        (void)esp_wifi_set_ps(WIFI_PS_NONE);
    }

    httpd_resp_set_type(req, "audio/wav");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (httpd_resp_send_chunk(req, (const char *)wav_hdr, sizeof(wav_hdr)) != ESP_OK) {
        if (ps_boosted) (void)esp_wifi_set_ps(prev_ps);
        fclose(fp);
        return ESP_FAIL;
    }

    const size_t batch_blocks = 16U; /* 4KB aligned SDMMC multi-block read */
    uint8_t *blk_buf = (uint8_t *)malloc(batch_blocks * 256U);
    int16_t *batch_pcm = (int16_t *)malloc(batch_blocks * 505U * sizeof(int16_t));
    if (!blk_buf || !batch_pcm) {
        if (ps_boosted) (void)esp_wifi_set_ps(prev_ps);
        free(blk_buf);
        free(batch_pcm);
        fclose(fp);
        return ESP_ERR_NO_MEM;
    }
    uint32_t emitted = 0U;
    uint32_t b = 0U;
    esp_err_t send_err = ESP_OK;
    while (b < total_blocks && emitted < total_samples) {
        uint32_t want_blocks = total_blocks - b;
        if (want_blocks > batch_blocks) want_blocks = (uint32_t)batch_blocks;
        size_t got_bytes = fread(blk_buf, 1, want_blocks * 256U, fp);
        uint32_t got_blocks = (uint32_t)(got_bytes / 256U);
        if (got_blocks == 0U) break;
        size_t batch_len = 0U;
        for (uint32_t i = 0U; i < got_blocks && emitted < total_samples; ++i) {
            size_t n = convoai_rec_decode_ognd_block(blk_buf + (i * 256U), batch_pcm + batch_len);
            if (emitted + n > total_samples) n = total_samples - emitted;
            batch_len += n;
            emitted += (uint32_t)n;
        }
        if (batch_len > 0U && httpd_resp_send_chunk(req, (const char *)batch_pcm, batch_len * sizeof(int16_t)) != ESP_OK) {
            send_err = ESP_FAIL;
            break;
        }
        b += got_blocks;
    }
    free(blk_buf);
    free(batch_pcm);
    fclose(fp);
    if (ps_boosted) {
        (void)esp_wifi_set_ps(prev_ps);
    }
    if (send_err != ESP_OK) return send_err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* GET /api/v1/recordings/raw?name=REC_...ognd -> streams 4x smaller raw IMA-ADPCM .ognd */
static esp_err_t recordings_raw_get_handler(httpd_req_t *req)
{
    char query[96] = {0};
    char name[48] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK
        || httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
        return send_json_err(req, "400 Bad Request", "Missing ?name= parameter");
    }
    char path[128] = {0};
    if (!convoai_rec_resolve_path(name, path, sizeof(path))) {
        return send_json_err(req, "404 Not Found", "Recording not found");
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) return send_json_err(req, "500 Internal Server Error", "Failed opening recording");

    wifi_ps_type_t prev_ps = WIFI_PS_MIN_MODEM;
    bool ps_boosted = (esp_wifi_get_ps(&prev_ps) == ESP_OK && prev_ps != WIFI_PS_NONE);
    if (ps_boosted) (void)esp_wifi_set_ps(WIFI_PS_NONE);

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    uint8_t *buf = (uint8_t *)malloc(4096U);
    esp_err_t send_err = ESP_OK;
    if (!buf) {
        send_err = ESP_ERR_NO_MEM;
    } else {
        while (true) {
            size_t n = fread(buf, 1, 4096U, fp);
            if (n == 0U) break;
            if (httpd_resp_send_chunk(req, (const char *)buf, (ssize_t)n) != ESP_OK) {
                send_err = ESP_FAIL;
                break;
            }
        }
        free(buf);
    }
    fclose(fp);
    if (ps_boosted) (void)esp_wifi_set_ps(prev_ps);
    if (send_err != ESP_OK) return send_err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* DELETE /api/v1/recordings?name=REC_...ognd */
static esp_err_t recordings_delete_handler(httpd_req_t *req)
{
    char query[96] = {0};
    char name[48] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK
        || httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
        return send_json_err(req, "400 Bad Request", "Missing ?name= parameter");
    }
    esp_err_t err = convoai_rec_delete(name);
    if (err != ESP_OK) {
        return send_json_err(req, err == ESP_ERR_NOT_FOUND ? "404 Not Found" : "409 Conflict",
                             "Unable to delete recording");
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "deleted", name);
    return send_cjson(req, resp);
}

/* GET /api/v1/tools/alarms */
static esp_err_t tools_alarms_get_handler(httpd_req_t *req)
{
    return send_cjson(req, convoai_alarm_state_json());
}

/* POST /api/v1/tools/exec — Unified Hardware Function Calling Executor */
static esp_err_t tools_exec_post_handler(httpd_req_t *req)
{
    cJSON *json = recv_json_body(req, false);
    if (!json) {
        return send_json_err(req, "400 Bad Request", "Invalid JSON body");
    }
    const cJSON *jtool = cJSON_GetObjectItemCaseSensitive(json, "tool");
    const cJSON *jargs = cJSON_GetObjectItemCaseSensitive(json, "args");
    if (!cJSON_IsString(jtool) || !jtool->valuestring[0]) {
        cJSON_Delete(json);
        return send_json_err(req, "400 Bad Request", "Missing tool name");
    }
    const char *tool = jtool->valuestring;
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "tool", tool);

    if (strcmp(tool, "set_alarm") == 0) {
        const cJSON *jh = cJSON_GetObjectItemCaseSensitive(jargs, "hour");
        const cJSON *jm = cJSON_GetObjectItemCaseSensitive(jargs, "minute");
        const cJSON *jr = cJSON_GetObjectItemCaseSensitive(jargs, "repeat");
        const cJSON *jl = cJSON_GetObjectItemCaseSensitive(jargs, "label");
        if (!cJSON_IsNumber(jh) || !cJSON_IsNumber(jm)) {
            cJSON_Delete(resp); cJSON_Delete(json);
            return send_json_err(req, "400 Bad Request", "set_alarm requires numeric hour & minute");
        }
        uint32_t id = 0U;
        esp_err_t err = convoai_alarm_add((uint8_t)jh->valuedouble, (uint8_t)jm->valuedouble,
                                          cJSON_IsString(jr) ? jr->valuestring : "once",
                                          cJSON_IsString(jl) ? jl->valuestring : "Alarm", &id);
        if (err != ESP_OK) {
            cJSON_Delete(resp); cJSON_Delete(json);
            return send_json_err(req, "400 Bad Request", "Failed to add alarm");
        }
        cJSON_AddNumberToObject(resp, "alarm_id", (double)id);
        cJSON_AddItemToObject(resp, "state", convoai_alarm_state_json());
    } else if (strcmp(tool, "delete_alarm") == 0) {
        const cJSON *jid = cJSON_GetObjectItemCaseSensitive(jargs, "id");
        uint32_t id = cJSON_IsNumber(jid) ? (uint32_t)jid->valuedouble : 0U;
        (void)convoai_alarm_delete(id);
        cJSON_AddItemToObject(resp, "state", convoai_alarm_state_json());
    } else if (strcmp(tool, "list_alarms") == 0) {
        cJSON_AddItemToObject(resp, "state", convoai_alarm_state_json());
    } else if (strcmp(tool, "set_timer") == 0) {
        const cJSON *jsec = cJSON_GetObjectItemCaseSensitive(jargs, "seconds");
        const cJSON *jmin = cJSON_GetObjectItemCaseSensitive(jargs, "minutes");
        const cJSON *jl = cJSON_GetObjectItemCaseSensitive(jargs, "label");
        uint32_t dur = cJSON_IsNumber(jsec) ? (uint32_t)jsec->valuedouble
                       : (cJSON_IsNumber(jmin) ? (uint32_t)(jmin->valuedouble * 60.0) : 0U);
        if (convoai_timer_start(dur, cJSON_IsString(jl) ? jl->valuestring : "Timer") != ESP_OK) {
            cJSON_Delete(resp); cJSON_Delete(json);
            return send_json_err(req, "400 Bad Request", "set_timer requires positive seconds/minutes");
        }
        cJSON_AddNumberToObject(resp, "seconds", (double)dur);
        cJSON_AddItemToObject(resp, "state", convoai_alarm_state_json());
    } else if (strcmp(tool, "cancel_timer") == 0) {
        convoai_timer_cancel();
        cJSON_AddItemToObject(resp, "state", convoai_alarm_state_json());
    } else if (strcmp(tool, "dismiss_alarm") == 0) {
        cJSON_AddBoolToObject(resp, "dismissed", convoai_alarm_dismiss());
    } else if (strcmp(tool, "set_volume") == 0) {
        const cJSON *jv = cJSON_GetObjectItemCaseSensitive(jargs, "volume");
        const cJSON *jm = cJSON_GetObjectItemCaseSensitive(jargs, "muted");
        cJSON *patch = cJSON_CreateObject();
        cJSON *aud = cJSON_CreateObject();
        if (cJSON_IsNumber(jv)) {
            int v = (int)jv->valuedouble;
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            cJSON_AddNumberToObject(aud, "volume_pct", (double)v);
        }
        if (cJSON_IsBool(jm)) {
            cJSON_AddBoolToObject(aud, "muted", cJSON_IsTrue(jm));
        }
        cJSON_AddItemToObject(patch, "audio", aud);
        (void)convoai_config_apply_cjson(patch, true, NULL, NULL);
        cJSON_Delete(patch);
        convoai_config_t cfg;
        convoai_config_get_snapshot(&cfg);
        convoai_audio_set_output_config(cfg.volume, cfg.muted);
        cJSON_AddNumberToObject(resp, "volume", (double)cfg.volume);
        cJSON_AddBoolToObject(resp, "muted", cfg.muted);
    } else if (strcmp(tool, "set_brightness") == 0) {
        const cJSON *jb = cJSON_GetObjectItemCaseSensitive(jargs, "brightness");
        if (cJSON_IsNumber(jb)) {
            int b = (int)jb->valuedouble;
            if (b < 10) b = 10;
            if (b > 100) b = 100;
            cJSON *patch = cJSON_CreateObject();
            cJSON *sys = cJSON_CreateObject();
            cJSON_AddNumberToObject(sys, "brightness_pct", (double)b);
            cJSON_AddItemToObject(patch, "system", sys);
            (void)convoai_config_apply_cjson(patch, true, NULL, NULL);
            cJSON_Delete(patch);
            cJSON_AddNumberToObject(resp, "brightness", (double)b);
        }
    } else if (strcmp(tool, "read_environment") == 0) {
        opengnd_hil_probe_t probe;
        opengnd_lcd_hil_get_probe(&probe);
        cJSON_AddBoolToObject(resp, "env_valid", probe.env_valid);
        cJSON_AddNumberToObject(resp, "temp_c", (double)probe.temp_c);
        cJSON_AddNumberToObject(resp, "rh_pct", (double)probe.rh_pct);
    } else if (strcmp(tool, "start_recording") == 0) {
        char name[48] = {0};
        esp_err_t err = convoai_rec_start(name, sizeof(name));
        cJSON_AddBoolToObject(resp, "started", err == ESP_OK);
        cJSON_AddStringToObject(resp, "name", name);
        if (err != ESP_OK) cJSON_AddStringToObject(resp, "error", err == ESP_ERR_NOT_FOUND ? "no_sdcard" : "rec_failed");
    } else if (strcmp(tool, "stop_recording") == 0) {
        (void)convoai_rec_stop();
        cJSON_AddBoolToObject(resp, "stopped", true);
    } else if (strcmp(tool, "list_recordings") == 0) {
        cJSON_AddItemToObject(resp, "recordings", convoai_rec_list_json());
    } else {
        cJSON_Delete(resp); cJSON_Delete(json);
        return send_json_err(req, "400 Bad Request", "Unknown tool name");
    }

    if (s_on_dirty) s_on_dirty();
    cJSON_Delete(json);
    return send_cjson(req, resp);
}

esp_err_t convoai_http_register(httpd_handle_t server, convoai_http_dirty_cb_t on_dirty)
{
    if (!server) return ESP_ERR_INVALID_ARG;
    s_on_dirty = on_dirty;

    const httpd_uri_t routes[] = {
#if CONFIG_HTTPD_WS_SUPPORT
        {.uri = "/api/local-talk/ws", .method = HTTP_GET, .handler = convoai_local_lan_ws, .is_websocket = true},
#endif
        {.uri = "/api/v1/convoai/local-intercom", .method = HTTP_POST, .handler = convoai_local_lan_post, .user_ctx = NULL},
        {.uri = "/api/v1/device/config",     .method = HTTP_GET,  .handler = device_config_get_handler,     .user_ctx = NULL},
        {.uri = "/api/v1/device/config",     .method = HTTP_POST, .handler = device_config_post_handler,    .user_ctx = NULL},
        {.uri = "/api/v1/device/audio-test", .method = HTTP_POST, .handler = device_audio_test_post_handler,.user_ctx = NULL},
        {.uri = "/api/v1/convoai/state",     .method = HTTP_GET,  .handler = convoai_state_get_handler,     .user_ctx = NULL},
        {.uri = "/api/v1/convoai/start",     .method = HTTP_POST, .handler = convoai_start_post_handler,    .user_ctx = NULL},
        {.uri = "/api/v1/convoai/stop",      .method = HTTP_POST, .handler = convoai_stop_post_handler,     .user_ctx = NULL},
        {.uri = "/api/v1/convoai/intercom",  .method = HTTP_POST, .handler = convoai_intercom_post_handler, .user_ctx = NULL},
        {.uri = "/api/v1/recordings",        .method = HTTP_GET,    .handler = recordings_list_get_handler,     .user_ctx = NULL},
        {.uri = "/api/v1/recordings",        .method = HTTP_DELETE, .handler = recordings_delete_handler,       .user_ctx = NULL},
        {.uri = "/api/v1/recordings/start",  .method = HTTP_POST,   .handler = recordings_start_post_handler,   .user_ctx = NULL},
        {.uri = "/api/v1/recordings/stop",   .method = HTTP_POST,   .handler = recordings_stop_post_handler,    .user_ctx = NULL},
        {.uri = "/api/v1/recordings/download", .method = HTTP_GET,  .handler = recordings_download_get_handler, .user_ctx = NULL},
        {.uri = "/api/v1/recordings/raw",      .method = HTTP_GET,  .handler = recordings_raw_get_handler,      .user_ctx = NULL},
        {.uri = "/api/v1/tools/alarms",      .method = HTTP_GET,    .handler = tools_alarms_get_handler,        .user_ctx = NULL},
        {.uri = "/api/v1/tools/exec",        .method = HTTP_POST,   .handler = tools_exec_post_handler,         .user_ctx = NULL},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        esp_err_t err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register %s: %s", routes[i].uri, esp_err_to_name(err));
            return err;
        }
    }
    ESP_LOGI(TAG, "Registered ConvoAI port-80 REST API routes");
    return ESP_OK;
}
