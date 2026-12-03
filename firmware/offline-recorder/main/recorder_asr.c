/**
 * @file recorder_asr.c
 * @brief ESP32-S3 Standalone Dynamic ASR Engine (LAN Local Whisper/SenseVoice + Cloud BYOK Fallback)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "recorder_asr.h"
#include "recorder_storage.h"
#include "recorder_ui.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "rec_asr";

#define NVS_ASR_NS              "rec_asr"
#define ASR_SAMPLE_RATE         16000U
#define ASR_SLICE_SAMPLES       (ASR_SAMPLE_RATE * 45U / 10U) /* 4.5s = 72,000 samples (144 KB) */
#define ASR_MIN_FLUSH_SAMPLES   (ASR_SAMPLE_RATE * 1U)        /* 1.0s minimum voiced tail */
#define ASR_VAD_RMS_THRESHOLD   200U
#define ASR_RESP_BUF_CAP        4096U

typedef struct {
    bool enabled;
    char local_url[160];
    char cloud_url[160];
    char cloud_api_key[160];
    char model[64];
    char language[16];
} asr_cfg_t;

static SemaphoreHandle_t s_lock = NULL;
static SemaphoreHandle_t s_job_sem = NULL;
static asr_cfg_t s_cfg = {
    .enabled = true,
    .local_url = "",
    .cloud_url = "",
    .cloud_api_key = "",
    .model = "whisper-1",
    .language = "",
};

static int16_t *s_acc_buf = NULL;   /* PSRAM 144KB accumulation buffer */
static int16_t *s_job_buf = NULL;   /* PSRAM 144KB upload job buffer */
static size_t s_acc_len = 0U;
static uint64_t s_acc_energy_sum = 0ULL;
static uint32_t s_acc_start_sec = 0U;

static volatile bool s_job_pending = false;
static size_t s_job_samples = 0U;
static uint32_t s_job_sec = 0U;
static char s_job_rec_file[48] = "";

static volatile bool s_rec_active = false;
static volatile bool s_wifi_sta_ready = false;
static volatile bool s_battery_ok = true;
static char s_active_rec_file[48] = "";
static int64_t s_rec_start_us = 0;

static rec_asr_state_t s_state = REC_ASR_STATE_OFF;
static uint32_t s_chunks_ok = 0U;
static uint32_t s_chunks_err = 0U;
static char s_status_note[48] = "";
static char s_lines[REC_ASR_MAX_LINES][REC_ASR_LINE_BYTES];
static uint8_t s_line_count = 0U;

static void load_cfg_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_ASR_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t en = 1U;
    if (nvs_get_u8(h, "enabled", &en) == ESP_OK) s_cfg.enabled = (en != 0U);
    size_t sz;
    sz = sizeof(s_cfg.local_url);     (void)nvs_get_str(h, "local_url", s_cfg.local_url, &sz);
    sz = sizeof(s_cfg.cloud_url);     (void)nvs_get_str(h, "cloud_url", s_cfg.cloud_url, &sz);
    sz = sizeof(s_cfg.cloud_api_key); (void)nvs_get_str(h, "cloud_key", s_cfg.cloud_api_key, &sz);
    sz = sizeof(s_cfg.model);         (void)nvs_get_str(h, "model", s_cfg.model, &sz);
    sz = sizeof(s_cfg.language);      (void)nvs_get_str(h, "lang", s_cfg.language, &sz);
    nvs_close(h);
    if (!s_cfg.model[0]) snprintf(s_cfg.model, sizeof(s_cfg.model), "whisper-1");
}

static void save_cfg_nvs_locked(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_ASR_NS, NVS_READWRITE, &h) != ESP_OK) return;
    (void)nvs_set_u8(h, "enabled", s_cfg.enabled ? 1U : 0U);
    (void)nvs_set_str(h, "local_url", s_cfg.local_url);
    (void)nvs_set_str(h, "cloud_url", s_cfg.cloud_url);
    (void)nvs_set_str(h, "cloud_key", s_cfg.cloud_api_key);
    (void)nvs_set_str(h, "model", s_cfg.model);
    (void)nvs_set_str(h, "lang", s_cfg.language);
    (void)nvs_commit(h);
    nvs_close(h);
}

static void push_subtitle_line_locked(const char *line)
{
    if (!line || !line[0]) return;
    if (s_line_count < REC_ASR_MAX_LINES) {
        snprintf(s_lines[s_line_count], REC_ASR_LINE_BYTES, "%s", line);
        s_line_count++;
    } else {
        for (uint8_t i = 0U; i + 1U < REC_ASR_MAX_LINES; ++i) {
            memcpy(s_lines[i], s_lines[i + 1U], REC_ASR_LINE_BYTES);
        }
        snprintf(s_lines[REC_ASR_MAX_LINES - 1U], REC_ASR_LINE_BYTES, "%s", line);
    }
}

/* Split UTF-8 transcript text into displayable ~17-CJK / ~34-ASCII char rows */
static void push_wrapped_text_locked(const char *raw)
{
    if (!raw) return;
    while (*raw && (*raw == ' ' || *raw == '\n' || *raw == '\r' || *raw == '\t')) raw++;
    if (!*raw) return;

    char line[REC_ASR_LINE_BYTES];
    size_t lpos = 0U;
    int col_units = 0; /* 1 unit = ASCII, 2 units = CJK/multibyte */

    const unsigned char *p = (const unsigned char *)raw;
    while (*p) {
        if (*p == '\r' || *p == '\n') {
            if (lpos > 0U) {
                line[lpos] = '\0';
                push_subtitle_line_locked(line);
                lpos = 0U;
                col_units = 0;
            }
            p++;
            continue;
        }
        size_t clen = 1U;
        int cunit = 1;
        if ((*p & 0xE0U) == 0xC0U) { clen = 2U; cunit = 2; }
        else if ((*p & 0xF0U) == 0xE0U) { clen = 3U; cunit = 2; }
        else if ((*p & 0xF8U) == 0xF0U) { clen = 4U; cunit = 2; }
        for (size_t k = 1U; k < clen; ++k) {
            if (!p[k]) { clen = k; break; }
        }
        if (col_units + cunit > 32 || lpos + clen >= sizeof(line) - 1U) {
            if (lpos > 0U) {
                line[lpos] = '\0';
                push_subtitle_line_locked(line);
            }
            lpos = 0U;
            col_units = 0;
            if (*p == ' ') { p++; continue; }
        }
        memcpy(line + lpos, p, clen);
        lpos += clen;
        col_units += cunit;
        p += clen;
    }
    if (lpos > 0U) {
        line[lpos] = '\0';
        push_subtitle_line_locked(line);
    }
}

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} http_resp_acc_t;

static esp_err_t asr_http_event_cb(esp_http_client_event_t *evt)
{
    http_resp_acc_t *acc = (http_resp_acc_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && acc && evt->data && evt->data_len > 0) {
        size_t avail = (acc->cap > acc->len + 1U) ? (acc->cap - acc->len - 1U) : 0U;
        size_t copy = ((size_t)evt->data_len < avail) ? (size_t)evt->data_len : avail;
        if (copy > 0U) {
            memcpy(acc->buf + acc->len, evt->data, copy);
            acc->len += copy;
            acc->buf[acc->len] = '\0';
        }
    }
    return ESP_OK;
}

static bool post_wav_to_endpoint(const char *url,
                                 const char *api_key,
                                 const char *model,
                                 const char *lang,
                                 const int16_t *pcm,
                                 size_t sample_count,
                                 int timeout_ms,
                                 char *out_text,
                                 size_t out_cap,
                                 int *out_status)
{
    if (!url || !url[0] || !pcm || sample_count == 0U) return false;

    static const char *BOUNDARY = "----OpenGNDASRBoundary7f3a";
    uint32_t pcm_bytes = (uint32_t)(sample_count * sizeof(int16_t));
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

    char prefix[384];
    int plen = snprintf(prefix, sizeof(prefix),
                        "--%s\r\n"
                        "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
                        "%s\r\n"
                        "--%s\r\n"
                        "Content-Disposition: form-data; name=\"response_format\"\r\n\r\n"
                        "json\r\n",
                        BOUNDARY, (model && model[0]) ? model : "whisper-1", BOUNDARY);
    if (lang && lang[0] && plen > 0 && (size_t)plen < sizeof(prefix) - 96U) {
        plen += snprintf(prefix + plen, sizeof(prefix) - (size_t)plen,
                         "--%s\r\n"
                         "Content-Disposition: form-data; name=\"language\"\r\n\r\n"
                         "%s\r\n",
                         BOUNDARY, lang);
    }
    plen += snprintf(prefix + plen, sizeof(prefix) - (size_t)plen,
                     "--%s\r\n"
                     "Content-Disposition: form-data; name=\"file\"; filename=\"slice.wav\"\r\n"
                     "Content-Type: audio/wav\r\n\r\n",
                     BOUNDARY);

    char suffix[64];
    int slen = snprintf(suffix, sizeof(suffix), "\r\n--%s--\r\n", BOUNDARY);
    if (plen <= 0 || slen <= 0) return false;

    size_t total_len = (size_t)plen + sizeof(wav_hdr) + pcm_bytes + (size_t)slen;
    char *resp_buf = (char *)heap_caps_calloc(1, ASR_RESP_BUF_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!resp_buf) resp_buf = (char *)calloc(1, ASR_RESP_BUF_CAP);
    if (!resp_buf) return false;

    http_resp_acc_t acc = {.buf = resp_buf, .len = 0U, .cap = ASR_RESP_BUF_CAP};
    esp_http_client_config_t hcfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = timeout_ms,
        .event_handler = asr_http_event_cb,
        .user_data = &acc,
        .buffer_size = 2048,
        .buffer_size_tx = 4096,
    };
    if (strncmp(url, "https://", 8) == 0) {
        hcfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (!client) {
        free(resp_buf);
        return false;
    }

    char ctype[96];
    snprintf(ctype, sizeof(ctype), "multipart/form-data; boundary=%s", BOUNDARY);
    esp_http_client_set_header(client, "Content-Type", ctype);
    if (api_key && api_key[0]) {
        char auth[200];
        snprintf(auth, sizeof(auth), "Bearer %s", api_key);
        esp_http_client_set_header(client, "Authorization", auth);
    }

    bool ok = false;
    int status = 0;
    if (esp_http_client_open(client, (int)total_len) == ESP_OK) {
        bool wr_ok = (esp_http_client_write(client, prefix, plen) == plen) &&
                     (esp_http_client_write(client, (const char *)wav_hdr, sizeof(wav_hdr)) == (int)sizeof(wav_hdr));
        size_t sent = 0U;
        const char *pcm_ptr = (const char *)pcm;
        while (wr_ok && sent < pcm_bytes) {
            size_t step = pcm_bytes - sent;
            if (step > 4096U) step = 4096U;
            int w = esp_http_client_write(client, pcm_ptr + sent, (int)step);
            if (w <= 0) { wr_ok = false; break; }
            sent += (size_t)w;
        }
        if (wr_ok && esp_http_client_write(client, suffix, slen) == slen) {
            (void)esp_http_client_fetch_headers(client);
            status = esp_http_client_get_status_code(client);
            char tmp[512];
            while (true) {
                int r = esp_http_client_read(client, tmp, sizeof(tmp));
                if (r <= 0) break;
                size_t avail = (acc.cap > acc.len + 1U) ? (acc.cap - acc.len - 1U) : 0U;
                size_t copy = ((size_t)r < avail) ? (size_t)r : avail;
                if (copy > 0U) {
                    memcpy(acc.buf + acc.len, tmp, copy);
                    acc.len += copy;
                    acc.buf[acc.len] = '\0';
                }
            }
            if (status >= 200 && status < 300) {
                cJSON *root = cJSON_Parse(acc.buf);
                if (root) {
                    const cJSON *jt = cJSON_GetObjectItemCaseSensitive(root, "text");
                    if (!cJSON_IsString(jt)) jt = cJSON_GetObjectItemCaseSensitive(root, "transcript");
                    if (cJSON_IsString(jt) && jt->valuestring) {
                        snprintf(out_text, out_cap, "%s", jt->valuestring);
                        ok = true;
                    }
                    cJSON_Delete(root);
                } else if (acc.len > 0U && acc.buf[0] != '<') {
                    snprintf(out_text, out_cap, "%s", acc.buf);
                    ok = true;
                }
            }
        }
        esp_http_client_close(client);
    }

    esp_http_client_cleanup(client);
    free(resp_buf);
    if (out_status) *out_status = status;
    return ok;
}

static void asr_worker_task(void *arg)
{
    (void)arg;
    char text[512];
    while (true) {
        if (xSemaphoreTake(s_job_sem, pdMS_TO_TICKS(500)) != pdTRUE) {
            continue;
        }
        if (!s_job_pending || !s_job_buf) continue;

        asr_cfg_t cfg;
        size_t samples = 0U;
        uint32_t sec = 0U;
        char rec_file[48] = {0};

        xSemaphoreTake(s_lock, portMAX_DELAY);
        cfg = s_cfg;
        samples = s_job_samples;
        sec = s_job_sec;
        snprintf(rec_file, sizeof(rec_file), "%s", s_job_rec_file);
        xSemaphoreGive(s_lock);

        if (!cfg.enabled || (!cfg.local_url[0] && !cfg.cloud_url[0])) {
            s_job_pending = false;
            continue;
        }
        if (!s_wifi_sta_ready || !s_battery_ok) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_state = REC_ASR_STATE_OFFLINE;
            snprintf(s_status_note, sizeof(s_status_note), "%s",
                     !s_battery_ok ? "Low battery (<20%)" : "Offline (TF only)");
            xSemaphoreGive(s_lock);
            s_job_pending = false;
            recorder_ui_mark_dirty();
            continue;
        }

        bool ok = false;
        bool used_cloud = false;
        int http_status = 0;
        memset(text, 0, sizeof(text));

        if (cfg.local_url[0]) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_state = REC_ASR_STATE_SENDING_LAN;
            xSemaphoreGive(s_lock);
            recorder_ui_mark_dirty();
            ok = post_wav_to_endpoint(cfg.local_url, NULL, cfg.model, cfg.language,
                                      s_job_buf, samples, 4000, text, sizeof(text), &http_status);
        }
        if (!ok && cfg.cloud_url[0]) {
            used_cloud = true;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_state = REC_ASR_STATE_SENDING_CLOUD;
            xSemaphoreGive(s_lock);
            recorder_ui_mark_dirty();
            ok = post_wav_to_endpoint(cfg.cloud_url, cfg.cloud_api_key, cfg.model, cfg.language,
                                      s_job_buf, samples, 8000, text, sizeof(text), &http_status);
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (ok) {
            s_chunks_ok++;
            s_state = used_cloud ? REC_ASR_STATE_ACTIVE_CLOUD : REC_ASR_STATE_ACTIVE_LAN;
            snprintf(s_status_note, sizeof(s_status_note), "%s",
                     used_cloud ? "Cloud BYOK OK" : "LAN Local OK");
            if (text[0]) {
                push_wrapped_text_locked(text);
            }
        } else {
            s_chunks_err++;
            s_state = REC_ASR_STATE_ERROR;
            snprintf(s_status_note, sizeof(s_status_note), "HTTP %d", http_status);
        }
        xSemaphoreGive(s_lock);

        if (ok && text[0] && rec_file[0]) {
            (void)recorder_storage_append_transcript(rec_file, sec, text);
        }

        s_job_pending = false;
        recorder_ui_mark_dirty();
    }
}

esp_err_t recorder_asr_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_job_sem) s_job_sem = xSemaphoreCreateBinary();
    if (!s_lock || !s_job_sem) return ESP_ERR_NO_MEM;

    load_cfg_nvs();
    s_acc_buf = (int16_t *)heap_caps_malloc(ASR_SLICE_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_job_buf = (int16_t *)heap_caps_malloc(ASR_SLICE_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_acc_buf || !s_job_buf) {
        ESP_LOGW(TAG, "PSRAM alloc for ASR slice buffers failed");
        return ESP_ERR_NO_MEM;
    }

    s_state = (s_cfg.enabled && (s_cfg.local_url[0] || s_cfg.cloud_url[0]))
                  ? REC_ASR_STATE_IDLE : REC_ASR_STATE_OFF;

    BaseType_t ok = xTaskCreate(asr_worker_task, "pn_asr", 8192, NULL, 3, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

bool recorder_asr_should_keep_wifi(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool keep = s_cfg.enabled && (s_cfg.local_url[0] != '\0' || s_cfg.cloud_url[0] != '\0');
    xSemaphoreGive(s_lock);
    return keep;
}

void recorder_asr_set_runtime_allow(bool wifi_sta_ready, bool battery_ok)
{
    s_wifi_sta_ready = wifi_sta_ready;
    s_battery_ok = battery_ok;
}

void recorder_asr_on_record_start(const char *rec_filename)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_rec_active = true;
    s_rec_start_us = esp_timer_get_time();
    s_acc_len = 0U;
    s_acc_energy_sum = 0ULL;
    s_acc_start_sec = 0U;
    s_line_count = 0U;
    memset(s_lines, 0, sizeof(s_lines));
    s_chunks_ok = 0U;
    s_chunks_err = 0U;
    snprintf(s_active_rec_file, sizeof(s_active_rec_file), "%s", rec_filename ? rec_filename : "");
    bool cfg_ok = s_cfg.enabled && (s_cfg.local_url[0] || s_cfg.cloud_url[0]);
    if (!cfg_ok) {
        s_state = REC_ASR_STATE_OFF;
        snprintf(s_status_note, sizeof(s_status_note), "ASR off");
    } else if (!s_wifi_sta_ready || !s_battery_ok) {
        s_state = REC_ASR_STATE_OFFLINE;
        snprintf(s_status_note, sizeof(s_status_note), "Offline (TF only)");
    } else {
        s_state = REC_ASR_STATE_LISTENING;
        snprintf(s_status_note, sizeof(s_status_note), "Listening...");
    }
    xSemaphoreGive(s_lock);
}

static void dispatch_acc_slice_locked(void)
{
    if (s_acc_len < ASR_MIN_FLUSH_SAMPLES || !s_acc_buf || !s_job_buf) {
        s_acc_len = 0U;
        s_acc_energy_sum = 0ULL;
        return;
    }
    uint32_t rms = (uint32_t)sqrt((double)(s_acc_energy_sum / (uint64_t)s_acc_len));
    if (rms >= ASR_VAD_RMS_THRESHOLD && !s_job_pending) {
        memcpy(s_job_buf, s_acc_buf, s_acc_len * sizeof(int16_t));
        s_job_samples = s_acc_len;
        s_job_sec = s_acc_start_sec;
        snprintf(s_job_rec_file, sizeof(s_job_rec_file), "%s", s_active_rec_file);
        s_job_pending = true;
        xSemaphoreGive(s_job_sem);
    }
    s_acc_len = 0U;
    s_acc_energy_sum = 0ULL;
    int64_t el = esp_timer_get_time() - s_rec_start_us;
    s_acc_start_sec = (el > 0) ? (uint32_t)(el / 1000000LL) : 0U;
}

void recorder_asr_on_record_stop(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_rec_active && s_cfg.enabled && (s_cfg.local_url[0] || s_cfg.cloud_url[0])) {
        dispatch_acc_slice_locked();
    }
    s_rec_active = false;
    xSemaphoreGive(s_lock);
}

void recorder_asr_push_pcm(const int16_t *samples, size_t count)
{
    if (!s_rec_active || !s_acc_buf || !samples || count == 0U || !s_lock) return;
    if (!s_cfg.enabled || (!s_cfg.local_url[0] && !s_cfg.cloud_url[0])) return;

    if (xSemaphoreTake(s_lock, 0) != pdTRUE) return; /* never block real-time audio task */
    size_t idx = 0U;
    while (idx < count) {
        size_t take = ASR_SLICE_SAMPLES - s_acc_len;
        if (take > count - idx) take = count - idx;
        memcpy(s_acc_buf + s_acc_len, samples + idx, take * sizeof(int16_t));
        for (size_t i = 0U; i < take; ++i) {
            int32_t v = samples[idx + i];
            s_acc_energy_sum += (uint64_t)(v * v);
        }
        s_acc_len += take;
        idx += take;
        if (s_acc_len >= ASR_SLICE_SAMPLES) {
            dispatch_acc_slice_locked();
        }
    }
    xSemaphoreGive(s_lock);
}

void recorder_asr_get_live(rec_asr_live_t *out_live)
{
    if (!out_live) return;
    memset(out_live, 0, sizeof(*out_live));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out_live->enabled = s_cfg.enabled;
    out_live->has_local = (s_cfg.local_url[0] != '\0');
    out_live->has_cloud = (s_cfg.cloud_url[0] != '\0');
    out_live->configured = out_live->has_local || out_live->has_cloud;
    out_live->state = s_state;
    out_live->chunks_ok = s_chunks_ok;
    out_live->chunks_err = s_chunks_err;
    snprintf(out_live->status_note, sizeof(out_live->status_note), "%s", s_status_note);
    out_live->line_count = s_line_count;
    memcpy(out_live->lines, s_lines, sizeof(s_lines));
    xSemaphoreGive(s_lock);
}

cJSON *recorder_asr_get_config_json(void)
{
    cJSON *o = cJSON_CreateObject();
    if (!s_lock) return o;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddBoolToObject(o, "enabled", s_cfg.enabled);
    cJSON_AddStringToObject(o, "local_url", s_cfg.local_url);
    cJSON_AddStringToObject(o, "cloud_url", s_cfg.cloud_url);
    cJSON_AddBoolToObject(o, "has_cloud_api_key", s_cfg.cloud_api_key[0] != '\0');
    cJSON_AddStringToObject(o, "model", s_cfg.model);
    cJSON_AddStringToObject(o, "language", s_cfg.language);
    cJSON_AddNumberToObject(o, "state", (double)s_state);
    cJSON_AddStringToObject(o, "status_note", s_status_note);
    xSemaphoreGive(s_lock);
    return o;
}

esp_err_t recorder_asr_apply_config_json(const cJSON *json)
{
    if (!s_lock || !cJSON_IsObject(json)) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const cJSON *jen = cJSON_GetObjectItemCaseSensitive(json, "enabled");
    if (cJSON_IsBool(jen)) s_cfg.enabled = cJSON_IsTrue(jen);
    const cJSON *jlu = cJSON_GetObjectItemCaseSensitive(json, "local_url");
    if (cJSON_IsString(jlu) && jlu->valuestring) snprintf(s_cfg.local_url, sizeof(s_cfg.local_url), "%s", jlu->valuestring);
    const cJSON *jcu = cJSON_GetObjectItemCaseSensitive(json, "cloud_url");
    if (cJSON_IsString(jcu) && jcu->valuestring) snprintf(s_cfg.cloud_url, sizeof(s_cfg.cloud_url), "%s", jcu->valuestring);
    const cJSON *jck = cJSON_GetObjectItemCaseSensitive(json, "cloud_api_key");
    if (cJSON_IsString(jck) && jck->valuestring) snprintf(s_cfg.cloud_api_key, sizeof(s_cfg.cloud_api_key), "%s", jck->valuestring);
    const cJSON *jmd = cJSON_GetObjectItemCaseSensitive(json, "model");
    if (cJSON_IsString(jmd) && jmd->valuestring && jmd->valuestring[0]) snprintf(s_cfg.model, sizeof(s_cfg.model), "%s", jmd->valuestring);
    const cJSON *jlg = cJSON_GetObjectItemCaseSensitive(json, "language");
    if (cJSON_IsString(jlg) && jlg->valuestring) snprintf(s_cfg.language, sizeof(s_cfg.language), "%s", jlg->valuestring);

    save_cfg_nvs_locked();
    if (!s_rec_active) {
        s_state = (s_cfg.enabled && (s_cfg.local_url[0] || s_cfg.cloud_url[0]))
                      ? REC_ASR_STATE_IDLE : REC_ASR_STATE_OFF;
    }
    xSemaphoreGive(s_lock);
    recorder_ui_mark_dirty();
    return ESP_OK;
}

bool recorder_asr_toggle_enabled(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg.enabled = !s_cfg.enabled;
    bool en = s_cfg.enabled;
    save_cfg_nvs_locked();
    xSemaphoreGive(s_lock);
    recorder_ui_mark_dirty();
    return en;
}
