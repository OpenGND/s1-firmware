/**
 * @file convoai_cloud.c
 * @brief OpenGND SKU-01 Cloud WebSocket conversation and Xiaozhi push client
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "convoai_cloud.h"
#include "convoai_audio.h"
#include "convoai_config.h"
#include "convoai_local_talk.h"
#include "opengnd_fw_switcher.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

static const char *TAG = "convoai_cloud";

#define HTTP_RESP_MAX_BYTES     8192U
#define WS_RX_MAX_BYTES         32768U
#define EDGE_VAD_SPEECH_THR     520U
#define EDGE_VAD_HANGOVER_MS    900LL
#define EDGE_CONNECT_TIMEOUT_US 15000000LL
#define TALK_UNAVAILABLE_NOTICE_US 2500000LL
#define EDGE_FIRST_LISTEN_US     8000000LL
#define EDGE_FOLLOWUP_LISTEN_US  4000000LL
#define EDGE_MAX_UTTERANCE_US   12000000LL
#define EDGE_REPLY_TIMEOUT_US   45000000LL
#define EDGE_OUTPUT_DRAIN_US      270000LL

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} http_accum_t;

static SemaphoreHandle_t s_lock = NULL;
static convoai_cloud_dirty_cb_t s_on_dirty = NULL;

static convoai_ui_state_t s_ui_state = CONVOAI_UI_IDLE;
static convoai_transport_t s_transport = CONVOAI_TRANSPORT_NONE;
static bool s_sta_connected = false;
static bool s_hil_locked = false;

static int64_t s_call_start_us = 0;
static int64_t s_edge_deadline_us = 0;
static uint32_t s_call_seq = 0U;
static char s_session_id[68] = {0};
static char s_channel_name[68] = {0};
static int s_session_http_status = 0;
static char s_status_note[128] = {0};
static int64_t s_talk_unavailable_until_us = 0;
static convoai_ui_state_t s_call_return_state = CONVOAI_UI_IDLE;
static char s_live_caption[256] = {0};

static char s_intercom_title[64] = {0};
static char s_intercom_body[1024] = {0};
static int s_intercom_scroll = 0;
static int s_intercom_total_lines = 0;

static bool s_call_task_busy = false;

/* Persistent Xiaozhi Push WS (/api/xiaozhi/ws) */
static esp_websocket_client_handle_t s_push_ws = NULL;
static bool s_push_ws_connected = false;
static char *s_push_rx_buf = NULL;
static size_t s_push_rx_len = 0U;
static uint8_t s_push_rx_op = 0U;
static int64_t s_last_push_ping_us = 0;

/* Ticketed cloud conversation (/api/v1/realtime/ws) */
static esp_websocket_client_handle_t s_edge_ws = NULL;
static bool s_edge_ws_connected = false;
static bool s_edge_disconnected = false;
static bool s_edge_listening = false;
static bool s_edge_tts_playing = false;
static bool s_edge_followup_pending = false;
static int64_t s_edge_drained_us = 0;
static bool s_edge_vad_speaking = false;
static int64_t s_edge_last_voice_us = 0;
static int64_t s_edge_speech_started_us = 0;
static char *s_edge_rx_buf = NULL;
static size_t s_edge_rx_len = 0U;
static uint8_t s_edge_rx_op = 0U;
static uint8_t s_edge_rx_fmt = 0U; /* 0 = ognd_adpcm, 1 = pcm16 */

static void lock_cloud(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock_cloud(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void mark_dirty(void)
{
    if (s_on_dirty) {
        s_on_dirty();
    }
}

static void derive_ws_url(const char *http_base, const char *path, char *out_ws, size_t out_cap)
{
    if (!http_base || !out_ws || out_cap == 0U) return;
    if (strncasecmp(http_base, "https://", 8) == 0) {
        snprintf(out_ws, out_cap, "wss://%s%s", http_base + 8, path ? path : "");
    } else if (strncasecmp(http_base, "http://", 7) == 0) {
        snprintf(out_ws, out_cap, "ws://%s%s", http_base + 7, path ? path : "");
    } else {
        snprintf(out_ws, out_cap, "wss://%s%s", http_base, path ? path : "");
    }
}

static esp_err_t http_ev_handler(esp_http_client_event_t *evt)
{
    http_accum_t *acc = (http_accum_t *)evt->user_data;
    if (!acc) return ESP_OK;

    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        size_t copy_len = (size_t)evt->data_len;
        if (acc->len + copy_len >= acc->cap) {
            copy_len = (acc->cap > acc->len + 1U) ? (acc->cap - acc->len - 1U) : 0U;
        }
        if (copy_len > 0U) {
            memcpy(acc->buf + acc->len, evt->data, copy_len);
            acc->len += copy_len;
            acc->buf[acc->len] = '\0';
        }
    }
    return ESP_OK;
}

static int http_post_json(const char *url,
                          const char *bearer_token,
                          const char *body_json,
                          char *out_resp,
                          size_t out_resp_cap,
                          char *error_note, size_t error_note_len)
{
    if (!url || !out_resp || out_resp_cap == 0U) return -1;
    out_resp[0] = '\0';

    http_accum_t acc = {
        .buf = out_resp,
        .len = 0U,
        .cap = out_resp_cap,
    };

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 12000,
        .event_handler = http_ev_handler,
        .user_data = &acc,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    if (strncasecmp(url, "https://", 8) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return -1;

    esp_http_client_set_header(cli, "Content-Type", "application/json");
    if (bearer_token && bearer_token[0]) {
        char auth[320];
        snprintf(auth, sizeof(auth), "Bearer %s", bearer_token);
        esp_http_client_set_header(cli, "Authorization", auth);
    }

    const char *payload = body_json ? body_json : "{}";
    esp_http_client_set_post_field(cli, payload, (int)strlen(payload));

    esp_err_t err = esp_http_client_perform(cli);
    int status = -1;
    if (err == ESP_OK) {
        status = esp_http_client_get_status_code(cli);
    } else {
        const int socket_errno = esp_http_client_get_errno(cli);
        int tls_error = 0, tls_flags = 0;
        esp_err_t tls_phase = esp_http_client_get_and_clear_last_tls_error(cli, &tls_error, &tls_flags);
        snprintf(error_note, error_note_len, "%s, socket=%d, TLS=%s (%d, flags=%d)",
                 esp_err_to_name(err), socket_errno, esp_err_to_name(tls_phase), tls_error, tls_flags);
        ESP_LOGW(TAG, "Realtime session request failed: %s", error_note);
    }
    esp_http_client_cleanup(cli);
    return status;
}

static void on_mic_uplink_pcm(const int16_t *pcm16, size_t samples, void *user_ctx)
{
    (void)user_ctx;
    lock_cloud();
    if (s_transport == CONVOAI_TRANSPORT_EDGE_WS && s_edge_ws && s_edge_ws_connected &&
        s_edge_listening && !s_edge_tts_playing) {
        uint32_t avg = convoai_audio_get_last_mic_abs_avg();
        int64_t now_us = esp_timer_get_time();
        if (avg >= EDGE_VAD_SPEECH_THR) {
            if (!s_edge_vad_speaking) {
                s_edge_speech_started_us = now_us;
                s_edge_deadline_us = now_us + EDGE_MAX_UTTERANCE_US + 1000000LL;
            }
            s_edge_vad_speaking = true;
            s_edge_last_voice_us = now_us;
        }
        if (s_edge_vad_speaking) {
            (void)esp_websocket_client_send_bin(
                s_edge_ws, (const char *)pcm16, (int)(samples * sizeof(int16_t)), pdMS_TO_TICKS(20));
            if ((now_us - s_edge_last_voice_us) >= (EDGE_VAD_HANGOVER_MS * 1000LL) ||
                now_us - s_edge_speech_started_us >= EDGE_MAX_UTTERANCE_US) {
                s_edge_vad_speaking = false;
                s_edge_listening = false;
                s_edge_deadline_us = now_us + EDGE_REPLY_TIMEOUT_US;
                static const char *k_stop_msg = "{\"type\":\"listen\",\"state\":\"stop\"}";
                (void)esp_websocket_client_send_text(
                    s_edge_ws, k_stop_msg, (int)strlen(k_stop_msg), pdMS_TO_TICKS(50));
            }
        }
    }
    unlock_cloud();
}

static void handle_audio_b64_payload(const char *b64_str, const char *fmt_hint)
{
    if (!b64_str || !b64_str[0]) return;
    size_t slen = strlen(b64_str);
    size_t cap = (slen * 3U) / 4U + 8U;
    uint8_t *raw = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw) raw = (uint8_t *)malloc(cap);
    if (!raw) return;

    size_t out_len = 0U;
    if (mbedtls_base64_decode(raw, cap, &out_len, (const unsigned char *)b64_str, slen) == 0 && out_len > 4U) {
        if ((out_len >= 17U && memcmp(raw, "OGND", 4) == 0) ||
            (fmt_hint && strcasestr(fmt_hint, "adpcm") != NULL)) {
            convoai_audio_push_downlink_adpcm(raw, out_len);
        } else if (out_len > 44U && memcmp(raw, "RIFF", 4) == 0 && memcmp(raw + 8, "WAVE", 4) == 0) {
            convoai_audio_push_downlink_pcm16((const int16_t *)(raw + 44), (out_len - 44U) / 2U);
        } else {
            convoai_audio_push_downlink_pcm16((const int16_t *)raw, out_len / 2U);
        }
    }
    free(raw);
}

static void activate_intercom(const char *title, const char *body, bool chime)
{
    lock_cloud();
    s_hil_locked = false;
    snprintf(s_intercom_title, sizeof(s_intercom_title), "%s",
             (title && title[0]) ? title : "INTERCOM");
    snprintf(s_intercom_body, sizeof(s_intercom_body), "%s", body ? body : "");
    s_intercom_scroll = 0;
    s_intercom_total_lines = 0;
    if (s_ui_state != CONVOAI_UI_LIVE && s_ui_state != CONVOAI_UI_CONNECTING) {
        s_ui_state = CONVOAI_UI_INTERCOM;
    } else {
        snprintf(s_live_caption, sizeof(s_live_caption), "%.48s: %.190s",
                 s_intercom_title, s_intercom_body);
    }
    unlock_cloud();

    if (chime) {
        convoai_audio_play_chime(CONVOAI_CHIME_INTERCOM);
    }
    mark_dirty();
}

static void handle_cloud_json_frame(const char *json_str, size_t len, bool is_edge_ws)
{
    cJSON *root = cJSON_ParseWithLength(json_str, len);
    if (!root) return;

    const cJSON *j_type = cJSON_GetObjectItemCaseSensitive(root, "type");
    const char *type = cJSON_IsString(j_type) ? j_type->valuestring : "";

    if (strcmp(type, "config_sync") == 0) {
        bool reb = false;
        bool reconn = false;
        if (convoai_config_apply_cjson(root, true, &reb, &reconn)) {
            convoai_config_t cfg;
            convoai_config_get_snapshot(&cfg);
            convoai_audio_set_output_config(cfg.volume, cfg.muted);
            ESP_LOGI(TAG, "Applied cloud config_sync (persona=%s lang=%s)",
                     cfg.live_persona_id, cfg.ui_lang_raw);
            mark_dirty();
        }
        cJSON_Delete(root);
        return;
    }

    if (strcmp(type, "relay_command") == 0) {
        const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "command");
        const cJSON *j_kind = cJSON_GetObjectItemCaseSensitive(cmd, "kind");
        const cJSON *j_text = cJSON_GetObjectItemCaseSensitive(cmd, "text");
        if (cJSON_IsString(j_kind) && strcmp(j_kind->valuestring, "clock_intercom") == 0 &&
            cJSON_IsString(j_text) && j_text->valuestring[0]) {
            activate_intercom("Cloud Intercom", j_text->valuestring, true);
        }
        cJSON_Delete(root);
        return;
    }

    if (strcmp(type, "clock_intercom") == 0 ||
        strcmp(type, "clock_screen_push") == 0 ||
        strcmp(type, "remote_agent_brief") == 0) {
        const cJSON *j_title = cJSON_GetObjectItemCaseSensitive(root, "title");
        const cJSON *j_text  = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (!cJSON_IsString(j_text)) j_text = cJSON_GetObjectItemCaseSensitive(root, "summary");
        if (!cJSON_IsString(j_text)) j_text = cJSON_GetObjectItemCaseSensitive(root, "message");
        if (!cJSON_IsString(j_text)) j_text = cJSON_GetObjectItemCaseSensitive(root, "body");

        const char *title = (cJSON_IsString(j_title) && j_title->valuestring[0])
                                ? j_title->valuestring
                                : "Clock Push";
        const char *body = (cJSON_IsString(j_text) && j_text->valuestring)
                               ? j_text->valuestring
                               : "";

        const cJSON *j_aud = cJSON_GetObjectItemCaseSensitive(root, "audio_b64");
        if (!cJSON_IsString(j_aud)) j_aud = cJSON_GetObjectItemCaseSensitive(root, "adpcm_b64");
        if (!cJSON_IsString(j_aud)) j_aud = cJSON_GetObjectItemCaseSensitive(root, "audio_base64");
        const cJSON *j_fmt = cJSON_GetObjectItemCaseSensitive(root, "audio_format");
        if (cJSON_IsString(j_aud) && j_aud->valuestring[0]) {
            handle_audio_b64_payload(j_aud->valuestring, cJSON_IsString(j_fmt) ? j_fmt->valuestring : "");
        }
        activate_intercom(title, body, !(cJSON_IsString(j_aud) && j_aud->valuestring[0]));
        cJSON_Delete(root);
        return;
    }

    if (is_edge_ws) {
        if (strcmp(type, "hello") == 0) {
            const cJSON *session = cJSON_GetObjectItemCaseSensitive(root, "session_id");
            const cJSON *ap = cJSON_GetObjectItemCaseSensitive(root, "audio_params");
            const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(ap, "format");
            if (cJSON_IsString(fmt) && strcasestr(fmt->valuestring, "pcm") != NULL) {
                s_edge_rx_fmt = 1U;
            } else {
                s_edge_rx_fmt = 0U;
            }
            lock_cloud();
            const bool begin = s_ui_state == CONVOAI_UI_CONNECTING && s_edge_ws && s_edge_ws_connected;
            if (begin) {
                if (cJSON_IsString(session)) {
                    snprintf(s_session_id, sizeof(s_session_id), "%s", session->valuestring);
                }
                s_ui_state = CONVOAI_UI_LIVE;
                s_call_start_us = esp_timer_get_time();
                s_edge_deadline_us = s_call_start_us + EDGE_FIRST_LISTEN_US;
                snprintf(s_status_note, sizeof(s_status_note), "Cloud voice connected");
                static const char k_listen[] =
                    "{\"type\":\"listen\",\"state\":\"start\",\"mode\":\"auto\"}";
                (void)esp_websocket_client_send_text(s_edge_ws, k_listen,
                                                     sizeof(k_listen) - 1U, pdMS_TO_TICKS(100));
                s_edge_listening = true;
                (void)convoai_audio_set_live_streaming(true, on_mic_uplink_pcm, NULL);
                convoai_audio_play_chime(CONVOAI_CHIME_CONNECT);
            }
            unlock_cloud();
            if (begin) mark_dirty();
        } else if (strcmp(type, "stt") == 0) {
            const cJSON *jt = cJSON_GetObjectItemCaseSensitive(root, "text");
            if (cJSON_IsString(jt) && jt->valuestring[0]) {
                lock_cloud();
                snprintf(s_live_caption, sizeof(s_live_caption), "You: %s", jt->valuestring);
                unlock_cloud();
                mark_dirty();
            }
        } else if (strcmp(type, "llm") == 0) {
            const cJSON *jt = cJSON_GetObjectItemCaseSensitive(root, "text");
            if (cJSON_IsString(jt) && jt->valuestring[0]) {
                lock_cloud();
                snprintf(s_live_caption, sizeof(s_live_caption), "%s", jt->valuestring);
                unlock_cloud();
                mark_dirty();
            }
        } else if (strcmp(type, "tts") == 0) {
            const cJSON *js = cJSON_GetObjectItemCaseSensitive(root, "state");
            const char *st = cJSON_IsString(js) ? js->valuestring : "";
            if (strcmp(st, "start") == 0) {
                lock_cloud();
                s_edge_tts_playing = true;
                s_edge_deadline_us = esp_timer_get_time() + EDGE_REPLY_TIMEOUT_US;
                unlock_cloud();
            } else if (strcmp(st, "sentence_start") == 0) {
                const cJSON *jt = cJSON_GetObjectItemCaseSensitive(root, "text");
                if (cJSON_IsString(jt) && jt->valuestring[0]) {
                    lock_cloud();
                    snprintf(s_live_caption, sizeof(s_live_caption), "%s", jt->valuestring);
                    unlock_cloud();
                    mark_dirty();
                }
            } else if (strcmp(st, "stop") == 0) {
                lock_cloud();
                if (s_ui_state == CONVOAI_UI_LIVE && s_edge_ws_connected) {
                    s_edge_followup_pending = true;
                    s_edge_drained_us = 0;
                }
                unlock_cloud();
            }
        } else if (strcmp(type, "error") == 0) {
            const cJSON *jm = cJSON_GetObjectItemCaseSensitive(root, "message");
            if (cJSON_IsString(jm)) {
                lock_cloud();
                snprintf(s_status_note, sizeof(s_status_note), "%.120s", jm->valuestring);
                unlock_cloud();
                mark_dirty();
            }
        }
    }

    cJSON_Delete(root);
}

static void handle_ws_binary_audio(const uint8_t *data, size_t len, uint8_t fmt_hint)
{
    if (!data || len < 4U) return;
    if (len >= 17U && memcmp(data, "OGND", 4) == 0) {
        convoai_audio_push_downlink_adpcm(data, len);
    } else if (fmt_hint == 0U && (len % 2U == 1U || data[2] < 89U)) {
        convoai_audio_push_downlink_adpcm(data, len);
    } else {
        convoai_audio_push_downlink_pcm16((const int16_t *)data, len / 2U);
    }
}

static void ws_reassemble_and_dispatch(const esp_websocket_event_data_t *data,
                                       char **buf_ptr,
                                       size_t *len_ptr,
                                       uint8_t *op_ptr,
                                       bool is_edge_ws)
{
    if (!data || !data->data_ptr || data->data_len <= 0) return;

    if (!*buf_ptr) {
        *buf_ptr = (char *)heap_caps_malloc(WS_RX_MAX_BYTES + 1U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!*buf_ptr) *buf_ptr = (char *)malloc(WS_RX_MAX_BYTES + 1U);
        if (!*buf_ptr) return;
    }

    if (data->payload_offset == 0) {
        *len_ptr = 0U;
        if (data->op_code != 0) {
            *op_ptr = (uint8_t)data->op_code;
        }
    }

    size_t copy_len = (size_t)data->data_len;
    if (*len_ptr + copy_len > WS_RX_MAX_BYTES) {
        copy_len = WS_RX_MAX_BYTES - *len_ptr;
    }
    if (copy_len > 0U) {
        memcpy(*buf_ptr + *len_ptr, data->data_ptr, copy_len);
        *len_ptr += copy_len;
    }

    bool complete = (data->payload_offset + data->data_len >= data->payload_len);
    if (!complete) return;

    if (*op_ptr == 0x01U) {
        (*buf_ptr)[*len_ptr] = '\0';
        handle_cloud_json_frame(*buf_ptr, *len_ptr, is_edge_ws);
    } else if (*op_ptr == 0x02U) {
        handle_ws_binary_audio((const uint8_t *)(*buf_ptr), *len_ptr, is_edge_ws ? s_edge_rx_fmt : 0U);
    }
    *len_ptr = 0U;
}

static void push_ws_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED: {
            s_push_ws_connected = true;
            s_last_push_ping_us = esp_timer_get_time();
            convoai_config_t cfg;
            convoai_config_get_snapshot(&cfg);
            char hello[256];
            snprintf(hello, sizeof(hello),
                     "{\"type\":\"hello\",\"version\":1,\"transport\":\"websocket\","
                     "\"role_preset\":\"%s\","
                     "\"audio_params\":{\"format\":\"ognd_adpcm\",\"sample_rate\":16000,\"channels\":1}}",
                     convoai_persona_is_local(cfg.live_persona_id) ? convoai_persona_get(1)->id : cfg.live_persona_id);
            if (s_push_ws) {
                (void)esp_websocket_client_send_text(s_push_ws, hello, (int)strlen(hello), pdMS_TO_TICKS(100));
            }
            ESP_LOGI(TAG, "Cloud push WS connected (/api/xiaozhi/ws)");
            mark_dirty();
            break;
        }
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            s_push_ws_connected = false;
            mark_dirty();
            break;
        case WEBSOCKET_EVENT_DATA:
            ws_reassemble_and_dispatch(data, &s_push_rx_buf, &s_push_rx_len, &s_push_rx_op, false);
            break;
        default:
            break;
    }
}

static void edge_ws_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED: {
            lock_cloud();
            s_edge_ws_connected = s_edge_ws != NULL;
            s_edge_tts_playing = false;
            s_edge_vad_speaking = false;
            s_edge_listening = false;
            static const char *k_hello =
                "{\"type\":\"hello\",\"version\":1,\"transport\":\"websocket\","
                "\"audio_params\":{\"format\":\"pcm\",\"sample_rate\":16000,\"channels\":1,\"frame_duration\":20}}";
            if (s_edge_ws) {
                (void)esp_websocket_client_send_text(s_edge_ws, k_hello, (int)strlen(k_hello), pdMS_TO_TICKS(100));
            }
            unlock_cloud();
            ESP_LOGI(TAG, "Cloud WebSocket connected");
            mark_dirty();
            break;
        }
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
        case WEBSOCKET_EVENT_ERROR:
            lock_cloud();
            s_edge_ws_connected = false;
            s_edge_listening = false;
            if (s_edge_ws) s_edge_disconnected = true;
            unlock_cloud();
            mark_dirty();
            break;
        case WEBSOCKET_EVENT_DATA:
            ws_reassemble_and_dispatch(data, &s_edge_rx_buf, &s_edge_rx_len, &s_edge_rx_op, true);
            break;
        default:
            break;
    }
}

static void stop_push_ws_internal(void)
{
    if (s_push_ws) {
        esp_websocket_client_handle_t h = s_push_ws;
        s_push_ws = NULL;
        s_push_ws_connected = false;
        (void)esp_websocket_client_stop(h);
        (void)esp_websocket_client_destroy(h);
    }
}

static void start_push_ws_if_ready(void)
{
    if (!s_sta_connected || s_push_ws) {
        return;
    }
    convoai_config_t cfg;
    convoai_config_get_snapshot(&cfg);
    if (!cfg.device_token[0] || !cfg.cloud_base_url[0]) {
        return;
    }

    char ws_url[224];
    derive_ws_url(cfg.cloud_base_url, "/api/xiaozhi/ws", ws_url, sizeof(ws_url));

    char mac_col[24];
    convoai_format_device_mac_colon(mac_col, sizeof(mac_col));
    char hdrs[384];
    snprintf(hdrs, sizeof(hdrs),
             "Authorization: Bearer %s\r\n"
             "Device-Id: %s\r\n"
             "Client-Id: sku01-convoai\r\n",
             cfg.device_token, mac_col);

    esp_websocket_client_config_t wcfg = {
        .uri = ws_url,
        .headers = hdrs,
        .reconnect_timeout_ms = 12000,
        .network_timeout_ms = 10000,
        .buffer_size = 4096,
    };
    if (strncasecmp(ws_url, "wss://", 6) == 0) {
        wcfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    s_push_ws = esp_websocket_client_init(&wcfg);
    if (!s_push_ws) return;
    esp_websocket_register_events(s_push_ws, WEBSOCKET_EVENT_ANY, push_ws_event_handler, NULL);
    esp_err_t err = esp_websocket_client_start(s_push_ws);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to start push WS: %s", esp_err_to_name(err));
        stop_push_ws_internal();
    } else {
        ESP_LOGI(TAG, "Starting persistent push WS -> %s", ws_url);
    }
}

static void stop_edge_ws_internal(void)
{
    lock_cloud();
    esp_websocket_client_handle_t h = s_edge_ws;
    s_edge_ws = NULL;
    s_edge_ws_connected = false;
    s_edge_disconnected = false;
    s_edge_listening = false;
    s_edge_tts_playing = false;
    s_edge_followup_pending = false;
    s_edge_drained_us = 0;
    s_edge_deadline_us = 0;
    unlock_cloud();
    if (h) {
        (void)esp_websocket_client_stop(h);
        (void)esp_websocket_client_destroy(h);
    }
}

static void start_session_task(void *arg)
{
    const uint32_t my_seq = (uint32_t)(uintptr_t)arg;
    convoai_config_t cfg;
    convoai_config_get_snapshot(&cfg);

    char url[224];
    snprintf(url, sizeof(url), "%s/api/v1/realtime/session", cfg.cloud_base_url);
    const char *language = cfg.ui_lang_raw[0] ? cfg.ui_lang_raw : "en";
    cJSON *req = cJSON_CreateObject();
    if (req) {
        cJSON_AddStringToObject(req, "role_preset", cfg.live_persona_id);
        cJSON_AddStringToObject(req, "language", language);
    }
    char *body = req ? cJSON_PrintUnformatted(req) : NULL;
    cJSON_Delete(req);

    char *resp = (char *)heap_caps_malloc(HTTP_RESP_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!resp) resp = (char *)malloc(HTTP_RESP_MAX_BYTES);
    const bool secure_endpoint = strncasecmp(cfg.cloud_base_url, "https://", 8) == 0;
    char transport_error[96] = {0};
    int status = secure_endpoint && body && resp && !convoai_persona_is_local(cfg.live_persona_id)
        ? http_post_json(url, cfg.device_token, body, resp, HTTP_RESP_MAX_BYTES,
                         transport_error, sizeof(transport_error)) : -1;
    free(body);

    cJSON *json = resp && status == 200 ? cJSON_Parse(resp) : NULL;
    free(resp);
    const cJSON *j_ws = cJSON_GetObjectItemCaseSensitive(json, "ws_url");
    const char *ws_url = cJSON_IsString(j_ws) ? j_ws->valuestring : NULL;
    esp_websocket_client_handle_t client = NULL;
    const char *https_authority = secure_endpoint ? cfg.cloud_base_url + 8 : "";
    const size_t authority_len = strcspn(https_authority, "/?#");
    if (authority_len > 0 && ws_url && strncasecmp(ws_url, "wss://", 6) == 0 &&
        strcspn(ws_url + 6, "/?#") == authority_len &&
        strncasecmp(ws_url + 6, https_authority, authority_len) == 0) {
        const esp_websocket_client_config_t ecfg = {
            .uri = ws_url,
            .disable_auto_reconnect = true,
            .network_timeout_ms = 10000,
            .buffer_size = 4096,
            .crt_bundle_attach = esp_crt_bundle_attach,
        };
        client = esp_websocket_client_init(&ecfg);
    }
    cJSON_Delete(json);

    lock_cloud();
    const bool current = my_seq == s_call_seq && s_ui_state == CONVOAI_UI_CONNECTING && s_sta_connected;
    bool started = false;
    if (current) s_session_http_status = status;
    if (current && client &&
        esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, edge_ws_event_handler, NULL) == ESP_OK) {
        s_edge_ws = client;
        s_edge_disconnected = false;
        s_edge_deadline_us = esp_timer_get_time() + EDGE_CONNECT_TIMEOUT_US;
        s_transport = CONVOAI_TRANSPORT_EDGE_WS;
        started = esp_websocket_client_start(client) == ESP_OK;
        if (!started) {
            s_edge_ws = NULL;
            s_transport = CONVOAI_TRANSPORT_NONE;
        }
    }
    if (current && !started) {
        s_ui_state = s_call_return_state;
        s_talk_unavailable_until_us = esp_timer_get_time() + TALK_UNAVAILABLE_NOTICE_US;
        const char *note = !secure_endpoint ? "Cloud address must use HTTPS" :
                           status == 401 || status == 403 ? "Cloud device authorization rejected" :
                           status == 402 ? "Insufficient cloud credits" :
                           status == 409 ? "Selected partner is playback-only" :
                           status == 200 ? "Cloud WebSocket unavailable" :
                           status < 0 && transport_error[0] ? transport_error : "Cloud session request failed";
        snprintf(s_status_note, sizeof(s_status_note), "%s", note);
    }
    s_call_task_busy = false;
    unlock_cloud();

    if (client && !started) (void)esp_websocket_client_destroy(client);
    if (current && !started) convoai_audio_play_chime(CONVOAI_CHIME_ERROR);
    mark_dirty();
    vTaskDelete(NULL);
}

void convoai_cloud_init(convoai_cloud_dirty_cb_t on_dirty)
{
    s_on_dirty = on_dirty;
    lock_cloud();
    s_ui_state = CONVOAI_UI_IDLE;
    s_transport = CONVOAI_TRANSPORT_NONE;
    unlock_cloud();
}

void convoai_cloud_notify_network_ready(bool sta_connected)
{
    lock_cloud();
    s_sta_connected = sta_connected;
    unlock_cloud();
    if (sta_connected) {
        start_push_ws_if_ready();
    } else {
        stop_push_ws_internal();
    }
    mark_dirty();
}

void convoai_cloud_reconnect_push_ws(void)
{
    stop_push_ws_internal();
    if (s_sta_connected) {
        start_push_ws_if_ready();
    }
}

bool convoai_cloud_network_ready(void)
{
    lock_cloud();
    const bool ready = s_sta_connected;
    unlock_cloud();
    return ready;
}

bool convoai_cloud_call_active(void)
{
    lock_cloud();
    const bool active = s_call_task_busy || s_ui_state == CONVOAI_UI_CONNECTING || s_ui_state == CONVOAI_UI_LIVE;
    unlock_cloud();
    return active;
}

void convoai_cloud_start_session(void)
{
    convoai_config_t cfg;
    convoai_config_get_snapshot(&cfg);
    if (convoai_persona_is_local(cfg.live_persona_id) ||
        convoai_local_talk_view(NULL) != LOCAL_TALK_IDLE) return;

    lock_cloud();
    if (s_ui_state == CONVOAI_UI_CONNECTING || s_ui_state == CONVOAI_UI_LIVE || s_call_task_busy) {
        unlock_cloud();
        return;
    }
    if (!s_sta_connected || !cfg.device_token[0]) {
        s_talk_unavailable_until_us = esp_timer_get_time() + TALK_UNAVAILABLE_NOTICE_US;
        unlock_cloud();
        mark_dirty();
        return;
    }
    s_talk_unavailable_until_us = 0;
    s_hil_locked = false;
    s_call_return_state = s_ui_state;
    s_ui_state = CONVOAI_UI_CONNECTING;
    s_transport = CONVOAI_TRANSPORT_NONE;
    s_call_seq++;
    uint32_t seq = s_call_seq;
    s_session_id[0] = '\0';
    s_channel_name[0] = '\0';
    s_live_caption[0] = '\0';
    snprintf(s_status_note, sizeof(s_status_note), "Connecting to cloud voice...");
    s_call_task_busy = true;
    s_session_http_status = 0;
    unlock_cloud();

    mark_dirty();
    if (xTaskCreatePinnedToCore(start_session_task, "ca_call_start", 8192,
                                (void *)(uintptr_t)seq, 5, NULL, 0) != pdPASS) {
        lock_cloud();
        s_call_task_busy = false;
        s_ui_state = s_call_return_state;
        s_talk_unavailable_until_us = esp_timer_get_time() + TALK_UNAVAILABLE_NOTICE_US;
        snprintf(s_status_note, sizeof(s_status_note), "Task start failed");
        unlock_cloud();
        mark_dirty();
    }
}

void convoai_cloud_stop_session(void)
{
    bool play_hangup = false;

    lock_cloud();
    s_hil_locked = false;
    s_call_seq++;
    if (s_ui_state == CONVOAI_UI_LIVE || s_ui_state == CONVOAI_UI_CONNECTING) {
        play_hangup = (s_ui_state == CONVOAI_UI_LIVE);
    }
    s_session_id[0] = '\0';
    s_channel_name[0] = '\0';
    s_live_caption[0] = '\0';
    s_transport = CONVOAI_TRANSPORT_NONE;
    s_ui_state = CONVOAI_UI_IDLE;
    s_call_start_us = 0;
    s_status_note[0] = '\0';
    unlock_cloud();

    (void)convoai_audio_set_live_streaming(false, NULL, NULL);
    stop_edge_ws_internal();

    if (play_hangup) {
        convoai_audio_play_chime(CONVOAI_CHIME_HANGUP);
    }

    mark_dirty();
}

void convoai_cloud_dismiss_intercom(void)
{
    lock_cloud();
    s_hil_locked = false;
    if (s_ui_state == CONVOAI_UI_INTERCOM) {
        s_ui_state = CONVOAI_UI_IDLE;
    }
    unlock_cloud();
    mark_dirty();
}

void convoai_cloud_scroll_intercom(int delta)
{
    lock_cloud();
    int max_sc = (s_intercom_total_lines > 7) ? (s_intercom_total_lines - 7) : 0;
    int next = s_intercom_scroll + delta;
    if (next < 0) next = 0;
    if (next > max_sc) next = max_sc;
    s_intercom_scroll = next;
    unlock_cloud();
    mark_dirty();
}

void convoai_cloud_set_intercom_total_lines(int total_lines)
{
    lock_cloud();
    s_intercom_total_lines = total_lines;
    int max_sc = (total_lines > 7) ? (total_lines - 7) : 0;
    if (s_intercom_scroll > max_sc) {
        s_intercom_scroll = max_sc;
    }
    unlock_cloud();
}

void convoai_cloud_push_local_intercom(const char *title, const char *body, bool play_chime)
{
    activate_intercom(title, body, play_chime);
}

void convoai_cloud_hil_enter_live(void)
{
    lock_cloud();
    s_hil_locked = true;
    s_ui_state = CONVOAI_UI_LIVE;
    s_transport = CONVOAI_TRANSPORT_HIL_SIM;
    snprintf(s_session_id, sizeof(s_session_id), "ws_hil_demo_01");
    snprintf(s_channel_name, sizeof(s_channel_name), "ognd_hil_live");
    snprintf(s_status_note, sizeof(s_status_note), "Cloud WebSocket simulation");
    snprintf(s_live_caption, sizeof(s_live_caption),
             "Cloud voice simulation ready.");
    s_call_start_us = esp_timer_get_time() - 42000000LL;
    unlock_cloud();
    mark_dirty();
}

void convoai_cloud_hil_enter_intercom(const char *title, const char *body)
{
    lock_cloud();
    s_hil_locked = true;
    s_ui_state = CONVOAI_UI_INTERCOM;
    snprintf(s_intercom_title, sizeof(s_intercom_title), "%s",
             (title && title[0]) ? title : "INTERCOM");
    snprintf(s_intercom_body, sizeof(s_intercom_body), "%s", body ? body : "");
    s_intercom_scroll = 0;
    unlock_cloud();
    mark_dirty();
}

void convoai_cloud_hil_enter_idle(void)
{
    lock_cloud();
    s_hil_locked = false;
    s_ui_state = CONVOAI_UI_IDLE;
    s_transport = CONVOAI_TRANSPORT_NONE;
    s_status_note[0] = '\0';
    s_live_caption[0] = '\0';
    unlock_cloud();
    mark_dirty();
}

void convoai_cloud_tick_1hz(void)
{
    int64_t now_us = esp_timer_get_time();

    if (s_push_ws && s_push_ws_connected && (now_us - s_last_push_ping_us) >= 30000000LL) {
        s_last_push_ping_us = now_us;
        static const char *k_ping = "{\"type\":\"ping\"}";
        (void)esp_websocket_client_send_text(s_push_ws, k_ping, (int)strlen(k_ping), pdMS_TO_TICKS(50));
    }

    lock_cloud();
    const bool notice_expired = s_talk_unavailable_until_us > 0 && now_us >= s_talk_unavailable_until_us;
    if (notice_expired) s_talk_unavailable_until_us = 0;
    const bool opening = s_ui_state == CONVOAI_UI_CONNECTING;
    const bool expired = s_edge_ws && (s_edge_disconnected || !s_sta_connected ||
        (s_edge_deadline_us > 0 && now_us >= s_edge_deadline_us));
    if (!expired && s_edge_followup_pending && s_edge_ws && s_edge_ws_connected &&
        convoai_audio_pending_downlink_samples() == 0U) {
        if (s_edge_drained_us == 0) s_edge_drained_us = now_us;
        if (now_us - s_edge_drained_us >= EDGE_OUTPUT_DRAIN_US) {
            static const char k_listen[] = "{\"type\":\"listen\",\"state\":\"start\",\"mode\":\"auto\"}";
            (void)esp_websocket_client_send_text(s_edge_ws, k_listen,
                                                 sizeof(k_listen) - 1U, pdMS_TO_TICKS(50));
            s_edge_followup_pending = false;
            s_edge_tts_playing = false;
            s_edge_listening = true;
            s_edge_vad_speaking = false;
            s_edge_deadline_us = now_us + EDGE_FOLLOWUP_LISTEN_US;
        }
    }
    const bool station_connected = s_sta_connected;
    const bool edge_disconnected = s_edge_disconnected;
    unlock_cloud();
    if (expired) {
        convoai_cloud_stop_session();
        if (opening) {
            lock_cloud();
            snprintf(s_status_note, sizeof(s_status_note), "%s", !station_connected ? "Wi-Fi disconnected"
                : edge_disconnected ? "Cloud WebSocket connection closed" : "Cloud WebSocket handshake timed out");
            s_talk_unavailable_until_us = esp_timer_get_time() + TALK_UNAVAILABLE_NOTICE_US;
            unlock_cloud();
            mark_dirty();
        }
    }
    if (notice_expired) mark_dirty();
}

void convoai_cloud_get_snapshot(convoai_runtime_snapshot_t *out_snap)
{
    if (!out_snap) return;
    memset(out_snap, 0, sizeof(*out_snap));
    lock_cloud();
    out_snap->ui_state = s_ui_state;
    out_snap->transport = s_transport;
    out_snap->ws_push_connected = s_push_ws_connected;
    out_snap->station_connected = s_sta_connected;
    out_snap->session_http_status = s_session_http_status;
    out_snap->hil_locked = s_hil_locked;
    out_snap->talk_unavailable = s_talk_unavailable_until_us > esp_timer_get_time();
    if (s_ui_state == CONVOAI_UI_LIVE && s_call_start_us > 0) {
        int64_t dt = (esp_timer_get_time() - s_call_start_us) / 1000000LL;
        if (dt < 0) dt = 0;
        out_snap->call_elapsed_s = (uint32_t)dt;
    }
    snprintf(out_snap->session_id, sizeof(out_snap->session_id), "%s", s_session_id);
    snprintf(out_snap->channel_name, sizeof(out_snap->channel_name), "%s", s_channel_name);
    snprintf(out_snap->status_note, sizeof(out_snap->status_note), "%s", s_status_note);
    snprintf(out_snap->live_caption, sizeof(out_snap->live_caption), "%s", s_live_caption);
    snprintf(out_snap->intercom_title, sizeof(out_snap->intercom_title), "%s", s_intercom_title);
    snprintf(out_snap->intercom_body, sizeof(out_snap->intercom_body), "%s", s_intercom_body);
    out_snap->intercom_scroll = s_intercom_scroll;
    out_snap->intercom_total_lines = s_intercom_total_lines;
    unlock_cloud();

    if (out_snap->transport == CONVOAI_TRANSPORT_EDGE_WS) {
        out_snap->agora_connected = s_edge_ws_connected;
        out_snap->agora_remote_joined = s_edge_ws_connected;
    } else if (out_snap->transport == CONVOAI_TRANSPORT_HIL_SIM) {
        out_snap->agora_connected = true;
        out_snap->agora_remote_joined = true;
    }
}

const char *convoai_ui_state_str(convoai_ui_state_t st)
{
    switch (st) {
        case CONVOAI_UI_CONNECTING: return "CONVOAI_CONNECTING";
        case CONVOAI_UI_LIVE:       return "CONVOAI_LIVE";
        case CONVOAI_UI_INTERCOM:   return "CONVOAI_INTERCOM";
        case CONVOAI_UI_IDLE:
        default:                    return "CONVOAI_IDLE";
    }
}

const char *convoai_transport_str(convoai_transport_t tr)
{
    switch (tr) {
        case CONVOAI_TRANSPORT_EDGE_WS:   return "edge_ws";
        case CONVOAI_TRANSPORT_HIL_SIM:   return "hil_sim";
        case CONVOAI_TRANSPORT_NONE:
        default:                          return "none";
    }
}
