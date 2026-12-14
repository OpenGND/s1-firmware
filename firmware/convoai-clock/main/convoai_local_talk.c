/** USB and LAN voice turns through Desktop. SPDX-License-Identifier: Apache-2.0 */
#include "convoai_local_talk.h"
#include "convoai_tasks.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "convoai_audio.h"
#include "convoai_cloud.h"
#include "convoai_config.h"
#include "convoai_local_lan.h"
#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/base64.h"
#include "opengnd_lcd_hil.h"

#define HOST_TIMEOUT_US      12000000LL
#define REPLY_TIMEOUT_US    120000000LL
#define UPLOAD_TIMEOUT_US    15000000LL
#define NOTICE_TIMEOUT_US     3200000LL
#define VOICE_THRESHOLD          520U
#define VOICE_HANGOVER_US      900000LL
#define NO_VOICE_TIMEOUT_US   6000000LL
#define REC_LIMIT_SAMPLES    (12U * CONVOAI_AUDIO_SAMPLE_RATE_HZ)
#define MIN_TURN_SAMPLES     (CONVOAI_AUDIO_SAMPLE_RATE_HZ / 10U)
#define PREROLL_SAMPLES      (CONVOAI_AUDIO_SAMPLE_RATE_HZ / 4U)
#define PULL_LIMIT_BYTES          1200U
#define UPLOAD_LIMIT_BYTES   (256U * 1024U)
#define MCP_MAX_B64               4080U

typedef enum { HOST_OFF, HOST_READY, HOST_NO_MODEL } host_state_t;

static SemaphoreHandle_t s_lock;
static void (*s_dirty)(void);
static struct {
    host_state_t state;
    int64_t seen_us;
} s_hosts[LOCAL_TALK_TRANSPORT_COUNT];
static convoai_local_talk_transport_t s_turn_transport;
static convoai_local_talk_transport_t s_capture_transport;
static convoai_local_talk_transport_t s_upload_transport;
static convoai_local_talk_phase_t s_phase;
static convoai_talk_error_t s_error;
static int64_t s_error_until_us;
static int64_t s_started_us;
static int64_t s_last_voice_us;
static int64_t s_reply_deadline_us;
static int16_t *s_capture;
static size_t s_capture_samples;
static uint32_t s_seq;
static uint32_t s_last_played_seq;
static convoai_local_talk_transport_t s_last_played_transport;
static uint8_t *s_upload;
static size_t s_upload_total;
static size_t s_upload_used;
static uint32_t s_upload_seq;
static int64_t s_upload_deadline_us;

static const char *host_name(host_state_t host)
{
    switch (host) {
    case HOST_READY: return "ready";
    case HOST_NO_MODEL: return "model_unavailable";
    default: return "off";
    }
}

static host_state_t host_at(convoai_local_talk_transport_t transport, int64_t now)
{
    return now - s_hosts[transport].seen_us < HOST_TIMEOUT_US ? s_hosts[transport].state : HOST_OFF;
}

static bool link_up(convoai_local_talk_transport_t transport)
{
    if (transport == LOCAL_TALK_USB) return usb_serial_jtag_is_connected();
    if (transport == LOCAL_TALK_LAN) return convoai_local_lan_key_ready() && convoai_cloud_network_ready();
    return false;
}

static convoai_local_talk_transport_t selected_transport(int64_t now)
{
    if (s_phase != LOCAL_TALK_IDLE) return s_turn_transport;
    if (host_at(LOCAL_TALK_LAN, now) == HOST_READY && link_up(LOCAL_TALK_LAN)) return LOCAL_TALK_LAN;
    if (host_at(LOCAL_TALK_USB, now) == HOST_READY && link_up(LOCAL_TALK_USB)) return LOCAL_TALK_USB;
    return LOCAL_TALK_NO_TRANSPORT;
}

static const char *transport_name(convoai_local_talk_transport_t transport)
{
    if (transport == LOCAL_TALK_USB) return "usb";
    if (transport == LOCAL_TALK_LAN) return "lan";
    return "none";
}

static const char *phase_name(void)
{
    switch (s_phase) {
    case LOCAL_TALK_LISTENING: return "listening";
    case LOCAL_TALK_WAITING: return "waiting";
    case LOCAL_TALK_SPEAKING: return "speaking";
    default: return "idle";
    }
}

static uint32_t pending_seq(convoai_local_talk_transport_t transport)
{
    return s_phase == LOCAL_TALK_WAITING && s_capture_transport == transport ? s_seq : 0U;
}

static void publish(void)
{
    const int64_t now = esp_timer_get_time();
    opengnd_lcd_hil_set_extra_int("local_talk_seq", (int)pending_seq(LOCAL_TALK_USB));
    opengnd_lcd_hil_set_extra_str("local_talk_state", phase_name());
    opengnd_lcd_hil_set_extra_str("local_talk_turn_transport", s_turn_transport == LOCAL_TALK_NO_TRANSPORT
                                  ? "" : transport_name(s_turn_transport));
    opengnd_lcd_hil_set_extra_str("local_talk_transport", transport_name(selected_transport(now)));
#if CONFIG_HTTPD_WS_SUPPORT
    opengnd_lcd_hil_set_extra_bool("local_talk_lan_ws", true);
#endif
    opengnd_lcd_hil_set_extra_bool("local_talk_lan_ready", link_up(LOCAL_TALK_LAN));
    const char *host = host_name(host_at(LOCAL_TALK_USB, now));
    opengnd_lcd_hil_set_extra_str("local_talk_host", host);
    opengnd_lcd_hil_set_extra_str("local_talk_host_state", host);
    if (s_dirty) s_dirty();
}

static void drop_upload(void)
{
    free(s_upload);
    s_upload = NULL;
    s_upload_total = 0U;
    s_upload_used = 0U;
    s_upload_seq = 0U;
    s_upload_transport = LOCAL_TALK_NO_TRANSPORT;
    s_upload_deadline_us = 0;
}

static void reset_turn(convoai_talk_error_t error)
{
    convoai_audio_set_local_uplink(NULL);
    if (s_phase == LOCAL_TALK_SPEAKING && error != LOCAL_TALK_NO_ERROR) {
        convoai_audio_cancel_usb();
    }
    if (s_upload_seq) drop_upload();
    if (s_capture && s_capture_samples) {
        memset(s_capture, 0, s_capture_samples * sizeof(*s_capture));
    }
    s_phase = LOCAL_TALK_IDLE;
    s_turn_transport = LOCAL_TALK_NO_TRANSPORT;
    s_capture_samples = 0U;
    s_error = error;
    s_error_until_us = esp_timer_get_time() + NOTICE_TIMEOUT_US;
    publish();
}

static void complete_capture(int64_t now)
{
    convoai_audio_set_local_uplink(NULL);
    if (s_capture_samples < MIN_TURN_SAMPLES) {
        reset_turn(LOCAL_TALK_NO_VOICE);
        return;
    }
    s_phase = LOCAL_TALK_WAITING;
    s_capture_transport = s_turn_transport;
    s_seq = s_seq >= INT32_MAX ? 1U : s_seq + 1U;
    s_reply_deadline_us = now + REPLY_TIMEOUT_US;
    publish();
}

static void capture_frame(const int16_t *pcm, size_t samples, void *ctx)
{
    (void)ctx;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_phase == LOCAL_TALK_LISTENING) {
        int64_t now = esp_timer_get_time();
        bool speaking = convoai_audio_get_last_mic_abs_avg() >= VOICE_THRESHOLD;
        if (speaking && !s_last_voice_us && s_capture_samples > PREROLL_SAMPLES) {
            memmove(s_capture, s_capture + s_capture_samples - PREROLL_SAMPLES,
                    PREROLL_SAMPLES * sizeof(*s_capture));
            s_capture_samples = PREROLL_SAMPLES;
        }
        if (speaking) s_last_voice_us = now;
        size_t remaining = REC_LIMIT_SAMPLES - s_capture_samples;
        if (samples > remaining) samples = remaining;
        memcpy(s_capture + s_capture_samples, pcm, samples * sizeof(*pcm));
        s_capture_samples += samples;

        if (s_capture_samples == REC_LIMIT_SAMPLES
            || (s_last_voice_us && now - s_last_voice_us >= VOICE_HANGOVER_US)) {
            complete_capture(now);
        } else if (!s_last_voice_us && now - s_started_us >= NO_VOICE_TIMEOUT_US) {
            reset_turn(LOCAL_TALK_NO_VOICE);
        }
    }
    xSemaphoreGive(s_lock);
}

void convoai_local_talk_init(void (*dirty)(void))
{
    s_dirty = dirty;
    s_lock = xSemaphoreCreateMutex();
    publish();
}

static void start_or_send(bool send_if_listening)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int64_t now = esp_timer_get_time();
    const convoai_local_talk_transport_t transport = selected_transport(now);
    if (send_if_listening && s_phase == LOCAL_TALK_LISTENING) {
        complete_capture(now);
    } else if (s_phase == LOCAL_TALK_IDLE) {
        convoai_talk_error_t reason = LOCAL_TALK_NO_ERROR;
        if (transport == LOCAL_TALK_NO_TRANSPORT) {
            const bool usb_up = link_up(LOCAL_TALK_USB);
            const bool lan_up = link_up(LOCAL_TALK_LAN);
            if ((usb_up && host_at(LOCAL_TALK_USB, now) == HOST_NO_MODEL)
                || (lan_up && host_at(LOCAL_TALK_LAN, now) == HOST_NO_MODEL)) {
                reason = LOCAL_TALK_MODEL_UNAVAILABLE;
            } else if (usb_up || lan_up) {
                reason = LOCAL_TALK_DESKTOP_MISSING;
            } else {
                reason = LOCAL_TALK_USB_MISSING;
            }
        } else if (!convoai_audio_is_mic_ready() || convoai_audio_usb_playing()) {
            reason = LOCAL_TALK_AUDIO_UNAVAILABLE;
        }

        if (reason == LOCAL_TALK_NO_ERROR && !s_capture) {
            s_capture = heap_caps_malloc(REC_LIMIT_SAMPLES * sizeof(*s_capture),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!s_capture) reason = LOCAL_TALK_AUDIO_UNAVAILABLE;
        }
        if (reason != LOCAL_TALK_NO_ERROR) {
            reset_turn(reason);
        } else {
            s_capture_samples = 0U;
            s_last_voice_us = 0;
            s_started_us = now;
            s_error = LOCAL_TALK_NO_ERROR;
            s_phase = LOCAL_TALK_LISTENING;
            s_turn_transport = transport;
            convoai_audio_set_mic_muted(false);
            convoai_audio_set_local_uplink(capture_frame);
            publish();
        }
    }
    xSemaphoreGive(s_lock);
}

void convoai_local_talk_cancel(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_phase == LOCAL_TALK_SPEAKING) convoai_audio_cancel_usb();
    reset_turn(LOCAL_TALK_NO_ERROR);
    xSemaphoreGive(s_lock);
}

void convoai_local_talk_start(void)
{
    start_or_send(false);
}

void convoai_local_talk_toggle(void)
{
    start_or_send(true);
}

convoai_local_talk_phase_t convoai_local_talk_view(convoai_talk_error_t *error)
{
    if (!s_lock) {
        if (error) *error = LOCAL_TALK_NO_ERROR;
        return LOCAL_TALK_IDLE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const convoai_local_talk_phase_t phase = s_phase;
    if (error) *error = s_error;
    xSemaphoreGive(s_lock);
    return phase;
}

convoai_local_talk_transport_t convoai_local_talk_transport(void)
{
    if (!s_lock) return LOCAL_TALK_NO_TRANSPORT;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const convoai_local_talk_transport_t result = selected_transport(esp_timer_get_time());
    xSemaphoreGive(s_lock);
    return result;
}

void convoai_local_talk_add_lan_status(cJSON *response)
{
    char challenge[CONVOAI_LAN_CHALLENGE_STR_SIZE];
    convoai_local_lan_challenge(challenge);
    cJSON_AddStringToObject(response, "local_talk_lan_challenge", challenge);
#if CONFIG_HTTPD_WS_SUPPORT
    cJSON_AddBoolToObject(response, "local_talk_lan_ws", true);
#endif
    cJSON_AddBoolToObject(response, "local_talk_lan_ready", link_up(LOCAL_TALK_LAN));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int64_t now = esp_timer_get_time();
    cJSON_AddStringToObject(response, "local_talk_state", phase_name());
    cJSON_AddStringToObject(response, "local_talk_turn_transport", s_turn_transport == LOCAL_TALK_NO_TRANSPORT
                             ? "" : transport_name(s_turn_transport));
    cJSON_AddStringToObject(response, "local_talk_transport", transport_name(selected_transport(now)));
    cJSON_AddStringToObject(response, "local_talk_host_state", host_name(host_at(LOCAL_TALK_LAN, now)));
    cJSON_AddNumberToObject(response, "local_talk_seq", pending_seq(LOCAL_TALK_LAN));
    xSemaphoreGive(s_lock);
}

void convoai_local_talk_lan_key_changed(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_hosts[LOCAL_TALK_LAN].state = HOST_OFF;
    if (s_upload_transport == LOCAL_TALK_LAN) drop_upload();
    if (s_turn_transport == LOCAL_TALK_LAN) {
        reset_turn(LOCAL_TALK_DESKTOP_MISSING);
    } else {
        publish();
    }
    xSemaphoreGive(s_lock);
}

void convoai_local_talk_tick(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    bool host_changed = false;
    for (convoai_local_talk_transport_t transport = LOCAL_TALK_USB;
         transport < LOCAL_TALK_TRANSPORT_COUNT; ++transport) {
        if (s_hosts[transport].state != HOST_OFF && !link_up(transport)) {
            s_hosts[transport].state = HOST_OFF;
            host_changed = true;
        } else if (s_hosts[transport].state != HOST_OFF && host_at(transport, now) == HOST_OFF) {
            s_hosts[transport].state = HOST_OFF;
            host_changed = true;
        }
    }
    if (host_changed) publish();
    if (s_upload && now >= s_upload_deadline_us) drop_upload();
    if (s_phase == LOCAL_TALK_SPEAKING && !convoai_audio_usb_playing()) {
        reset_turn(LOCAL_TALK_NO_ERROR);
    } else if (s_phase == LOCAL_TALK_LISTENING || s_phase == LOCAL_TALK_WAITING) {
        const host_state_t host = host_at(s_turn_transport, now);
        if (!link_up(s_turn_transport)) {
            reset_turn(s_turn_transport == LOCAL_TALK_LAN ? LOCAL_TALK_LAN_LOST : LOCAL_TALK_USB_MISSING);
        } else if (host == HOST_NO_MODEL) reset_turn(LOCAL_TALK_MODEL_UNAVAILABLE);
        else if (s_phase == LOCAL_TALK_WAITING && now >= s_reply_deadline_us) {
            reset_turn(LOCAL_TALK_REPLY_FAILED);
        } else if (s_phase == LOCAL_TALK_LISTENING) {
            if (host == HOST_OFF) reset_turn(LOCAL_TALK_DESKTOP_MISSING);
            else if (now - s_started_us >= HOST_TIMEOUT_US + NO_VOICE_TIMEOUT_US) reset_turn(LOCAL_TALK_NO_VOICE);
        }
    }
    if (s_error != LOCAL_TALK_NO_ERROR && now >= s_error_until_us) {
        s_error = LOCAL_TALK_NO_ERROR;
        publish();
    }
    xSemaphoreGive(s_lock);
}

static uint32_t number(const cJSON *json, const char *name, uint32_t fallback)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, name);
    if (!cJSON_IsNumber(item) || !(item->valuedouble >= 0.0 && item->valuedouble <= UINT32_MAX)) return fallback;
    const uint32_t value = (uint32_t)item->valuedouble;
    return item->valuedouble == (double)value ? value : fallback;
}

static bool pull_audio(const cJSON *json, convoai_local_talk_transport_t transport, char *reply, size_t reply_size)
{
    const uint32_t seq = number(json, "seq", 0U);
    size_t offset = number(json, "offset", UINT32_MAX);
    size_t count = number(json, "max_bytes", PULL_LIMIT_BYTES);
    const size_t total = s_capture_samples * sizeof(*s_capture);
    if (!seq || seq != pending_seq(transport) || offset > total || (offset & 1U) != 0U) return false;
    if (count > PULL_LIMIT_BYTES) count = PULL_LIMIT_BYTES;
    if (count < 2U) return false;
    count &= ~(size_t)1U;
    if (count > total - offset) count = total - offset;

    int prefix = snprintf(reply, reply_size,
                          "{\"ok\":true,\"seq\":%lu,\"total_bytes\":%u,\"eof\":%s,\"data\":\"",
                          (unsigned long)seq, (unsigned)total, offset + count == total ? "true" : "false");
    if (prefix < 0 || (size_t)prefix + 4U >= reply_size) return false;
    size_t written = 0U;
    if (count != 0U &&
        mbedtls_base64_encode((unsigned char *)reply + prefix, reply_size - (size_t)prefix - 3U,
                              &written, (const unsigned char *)s_capture + offset, count) != 0) return false;
    memcpy(reply + prefix + written, "\"}", 3U);
    return true;
}

static const char *handle_tts(const cJSON *json, const char *action, convoai_local_talk_transport_t transport,
                              char *reply, size_t reply_size)
{
    const bool requested_seq = cJSON_GetObjectItemCaseSensitive(json, "seq") != NULL;
    const uint32_t seq = number(json, "seq", 0U);
    if (requested_seq && seq && strcmp(action, "tts_play") == 0 && seq == s_last_played_seq
        && transport == s_last_played_transport) {
        snprintf(reply, reply_size, "{\"ok\":true,\"playing\":true}");
        return NULL;
    }
    if (requested_seq && (!seq || seq != pending_seq(transport))) return "stale_seq";
    if (s_phase == LOCAL_TALK_LISTENING || s_phase == LOCAL_TALK_SPEAKING ||
        convoai_cloud_call_active()) return "tts busy";
    if (!requested_seq && (s_phase == LOCAL_TALK_WAITING || transport == LOCAL_TALK_LAN)) return "local_talk_seq_required";

    if (strcmp(action, "tts_begin") == 0) {
        size_t total = number(json, "total_bytes", 0U);
        if (total < 5U || total > UPLOAD_LIMIT_BYTES
            || number(json, "sample_rate", CONVOAI_AUDIO_SAMPLE_RATE_HZ) != CONVOAI_AUDIO_SAMPLE_RATE_HZ) {
            return "tts_begin invalid size or sample rate";
        }
        if (convoai_audio_usb_playing()) return "tts busy";
        drop_upload();
        s_upload = heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_upload) return "no_memory";
        s_upload_total = total;
        s_upload_transport = transport;
        s_upload_seq = s_phase == LOCAL_TALK_WAITING ? s_seq : 0U;
        s_upload_deadline_us = esp_timer_get_time() + UPLOAD_TIMEOUT_US;
        snprintf(reply, reply_size, "{\"ok\":true,\"total_bytes\":%u}", (unsigned)total);
        return NULL;
    }
    if (!s_upload || transport != s_upload_transport || (requested_seq && seq != s_upload_seq)) return "tts stage missing";
    if (strcmp(action, "tts_chunk") == 0) {
        size_t offset = number(json, "offset", UINT32_MAX);
        const char *data = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "data"));
        if (!data || offset > s_upload_used || offset >= s_upload_total) return "tts_chunk out of order";
        const size_t b64_len = strlen(data);
        uint8_t decoded[PULL_LIMIT_BYTES];
        size_t len = 0U;
        if (mbedtls_base64_decode(decoded, sizeof(decoded), &len, (const unsigned char *)data, b64_len) != 0
            || len == 0U || len > s_upload_total - offset) return "tts_chunk invalid size or base64";
        if (offset == s_upload_used) {
            memcpy(s_upload + offset, decoded, len);
            s_upload_used += len;
        } else if (len > s_upload_used - offset || memcmp(s_upload + offset, decoded, len) != 0) {
            return "tts_chunk out of order";
        }
        s_upload_deadline_us = esp_timer_get_time() + UPLOAD_TIMEOUT_US;
        snprintf(reply, reply_size, "{\"ok\":true,\"offset\":%u,\"bytes\":%u}", (unsigned)offset, (unsigned)len);
        return NULL;
    }
    if (s_upload_used != s_upload_total) return "tts incomplete";

    convoai_config_t cfg;
    convoai_config_get_snapshot(&cfg);
    if (!requested_seq && !cfg.tts_enabled) return "tts blocked";
    esp_err_t err = convoai_audio_queue_usb_adpcm(s_upload, s_upload_used);
    if (err != ESP_OK) return err == ESP_ERR_NOT_ALLOWED ? "tts muted" : "tts playback unavailable";
    s_upload = NULL;
    if (s_upload_seq && s_phase == LOCAL_TALK_WAITING && s_upload_seq == s_seq) {
        s_last_played_seq = s_seq;
        s_last_played_transport = transport;
        s_phase = LOCAL_TALK_SPEAKING;
        publish();
    }
    drop_upload();
    snprintf(reply, reply_size, "{\"ok\":true,\"playing\":true}");
    return NULL;
}

/* These short labels are populated only over USB or authenticated LAN. */
static char s_task_lines[CONVOAI_TASK_ROWS][CONVOAI_TASK_LINE_BYTES];

void convoai_local_talk_tasks_snapshot(char rows[CONVOAI_TASK_ROWS][CONVOAI_TASK_LINE_BYTES])
{
    if (!s_lock) {
        memset(rows, 0, sizeof(s_task_lines));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(rows, s_task_lines, sizeof(s_task_lines));
    xSemaphoreGive(s_lock);
}

static const char *dispatch_json(const cJSON *json, const char *action, convoai_local_talk_transport_t transport,
                                 char *reply, size_t reply_size)
{
    if (strncmp(action, "clock_task_", 11) == 0) {
        return convoai_tasks_command(action, json, reply, reply_size);
    }
    if (strcmp(action, "local_talk_host") == 0) {
        const char *state = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "state"));
        host_state_t next = HOST_OFF;
        if (!state) return "invalid_host_state";
        if (strcmp(state, "ready") == 0) next = HOST_READY;
        else if (strcmp(state, "model_unavailable") == 0) next = HOST_NO_MODEL;
        else if (strcmp(state, "off") != 0) return "invalid_host_state";
        const int64_t now = esp_timer_get_time();
        bool changed = host_at(transport, now) != next;
        s_hosts[transport].state = next;
        s_hosts[transport].seen_us = now;
        if (changed) publish();
    } else if (strcmp(action, "clock_tasks") == 0) {
        const cJSON *rows = cJSON_GetObjectItemCaseSensitive(json, "rows");
        if (!cJSON_IsArray(rows) || cJSON_GetArraySize(rows) > CONVOAI_TASK_ROWS) return "invalid_tasks";
        int count = cJSON_GetArraySize(rows);
        for (int i = 0; i < count; ++i) {
            const char *label = cJSON_GetStringValue(cJSON_GetArrayItem(rows, i));
            if (!label || strlen(label) >= CONVOAI_TASK_LINE_BYTES) return "invalid_task_label";
        }
        memset(s_task_lines, 0, sizeof(s_task_lines));
        for (int i = 0; i < count; ++i) {
            snprintf(s_task_lines[i], sizeof(s_task_lines[i]), "%s", cJSON_GetStringValue(cJSON_GetArrayItem(rows, i)));
        }
        if (s_dirty) s_dirty();
    } else if (strcmp(action, "local_talk_role") == 0) {
        if (s_phase != LOCAL_TALK_IDLE || convoai_cloud_call_active()) return "talk_busy";
        const char *role = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "role"));
        int index = convoai_persona_find_index(role);
        if (index < 0) return "invalid_role";
        const char *id = convoai_persona_get(index)->id;
        const char *wire_id = convoai_persona_wire_id(id);
        if (strcmp(role, wire_id) != 0) return "invalid_role";
        const cJSON *name_field = cJSON_GetObjectItemCaseSensitive(json, "display_name");
        if (name_field && !cJSON_IsString(name_field)) return "invalid_role_name";
        const char *display_name = cJSON_GetStringValue(name_field);
        if (convoai_config_set_role_profile(id, display_name) != ESP_OK) return "role_change_failed";
        if (display_name) opengnd_lcd_hil_set_extra_str("role_display_name", display_name);
        opengnd_lcd_hil_set_extra_str("local_talk_role", wire_id);
        snprintf(reply, reply_size, "{\"ok\":true,\"role\":\"%s\"}", wire_id);
        if (s_dirty) s_dirty();
        return NULL;
    } else if (strcmp(action, "local_talk_pull") == 0) {
        return pull_audio(json, transport, reply, reply_size) ? NULL : "capture_unavailable";
    } else if (strcmp(action, "local_talk_finish") == 0) {
        const uint32_t seq = number(json, "seq", 0U);
        const cJSON *ok = cJSON_GetObjectItemCaseSensitive(json, "ok");
        if (!seq || !cJSON_IsBool(ok) || seq != s_seq || transport != s_capture_transport) return "stale_seq";
        if (s_phase == LOCAL_TALK_WAITING) {
            reset_turn(cJSON_IsTrue(ok) ? LOCAL_TALK_NO_ERROR : LOCAL_TALK_REPLY_FAILED);
        } else if (s_phase == LOCAL_TALK_SPEAKING && !cJSON_IsTrue(ok)) {
            reset_turn(LOCAL_TALK_REPLY_FAILED);
        }
    } else if (strcmp(action, "tts_begin") == 0 || strcmp(action, "tts_chunk") == 0
               || strcmp(action, "tts_play") == 0) {
        return handle_tts(json, action, transport, reply, reply_size);
    } else {
        return "unsupported_action";
    }
    snprintf(reply, reply_size, "{\"ok\":true}");
    return NULL;
}

bool convoai_local_talk_dispatch_json(const cJSON *json, convoai_local_talk_transport_t transport,
                                     char *reply, size_t reply_size)
{
    const char *error = "invalid_mcp";
    const char *action = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "action"));
    if (action && s_lock && (transport == LOCAL_TALK_USB || transport == LOCAL_TALK_LAN)) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        error = dispatch_json(json, action, transport, reply, reply_size);
        xSemaphoreGive(s_lock);
    }
    if (error) snprintf(reply, reply_size, "{\"ok\":false,\"error\":\"%s\"}", error);
    return error == NULL;
}

bool convoai_local_talk_dispatch(const char *base64, char *reply, size_t reply_size)
{
    const char *error = "invalid_b64_mcp";
    const size_t size = strnlen(base64, MCP_MAX_B64 + 1U);
    if (size > 0U && size <= MCP_MAX_B64 && s_lock) {
        const size_t capacity = (size / 4U) * 3U + 2U;
        unsigned char *decoded = malloc(capacity);
        if (decoded) {
            size_t written = 0U;
            if (mbedtls_base64_decode(decoded, capacity - 1U, &written, (const unsigned char *)base64, size) == 0) {
                decoded[written] = '\0';
                cJSON *json = cJSON_ParseWithLengthOpts((const char *)decoded, written + 1U, NULL, true);
                const bool ok = convoai_local_talk_dispatch_json(json, LOCAL_TALK_USB, reply, reply_size);
                cJSON_Delete(json);
                free(decoded);
                return ok;
            }
            free(decoded);
        }
    }
    if (error) snprintf(reply, reply_size, "{\"ok\":false,\"error\":\"%s\"}", error);
    return error == NULL;
}
