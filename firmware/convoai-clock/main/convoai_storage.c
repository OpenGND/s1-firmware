/**
 * @file convoai_storage.c
 * @brief OpenGND SKU-01 Unified 256MB TF Card (/sdcard/opengnd), PSRAM Ring IMA-ADPCM Recorder,
 *        Persistent Alarms/Timers & Quota Protection.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "convoai_storage.h"
#include "board_pins.h"
#include "convoai_audio.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdmmc_cmd.h"

static const char *TAG = "convoai_stor";

#define SD_MOUNT_POINT          "/sdcard"
#define SD_ROOT_DIR             "/sdcard/opengnd"
#define SD_CFG_DIR              "/sdcard/opengnd/config"
#define SD_AUDIO_DIR            "/sdcard/opengnd/audio"
#define SD_REC_DIR              "/sdcard/opengnd/recordings"
#define SD_ALARMS_PATH          "/sdcard/opengnd/config/alarms.json"
#define NVS_ALARMS_NS           "ognd_alarms"
#define NVS_ALARMS_KEY          "list_json"

#define OGND_HDR_BYTES          32U
#define OGND_BLK_BYTES          256U
#define OGND_BLK_SAMPLES        505U
#define REC_RING_BYTES          (128U * 1024U)

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint16_t version;
    uint16_t codec;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t block_bytes;
    uint16_t block_samples;
    uint16_t reserved0;
    uint32_t total_samples;
    uint32_t data_bytes;
    uint8_t  reserved1[4];
} ognd_rec_hdr_t;

typedef struct {
    uint32_t id;
    uint8_t  hour;
    uint8_t  minute;
    bool     enabled;
    char     repeat[12]; /* "once" | "daily" | "weekdays" */
    char     label[48];
    int      last_fired_yday;
    int      last_fired_min;
} convoai_alarm_t;

static const int8_t s_ima_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

static const int16_t s_ima_step_table[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

static SemaphoreHandle_t s_lock = NULL;
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;

static sdmmc_card_t *s_sd_card = NULL;
static bool s_sd_mounted = false;
static uint32_t s_sd_total_mb = 0U;
static uint32_t s_sd_free_mb = 0U;

/* Recorder state */
static uint8_t *s_ring = NULL;
static volatile uint32_t s_ring_head = 0U;
static volatile uint32_t s_ring_tail = 0U;
static volatile bool s_rec_active = false;
static volatile bool s_rec_stop_req = false;
static TaskHandle_t s_rec_task = NULL;
static int s_rec_fd = -1;
static char s_rec_name[48] = {0};
static uint32_t s_rec_samples = 0U;
static uint32_t s_rec_data_bytes = 0U;
static int64_t s_rec_start_us = 0;

/* Alarms & Timer state */
static convoai_alarm_t s_alarms[CONVOAI_MAX_ALARMS];
static uint8_t s_alarm_count = 0U;
static uint32_t s_next_alarm_id = 1U;
static bool s_timer_active = false;
static uint32_t s_timer_remaining_s = 0U;
static char s_timer_label[48] = {0};
static bool s_ringing = false;
static char s_ringing_label[48] = {0};
static int64_t s_last_ring_chime_us = 0;

static void ensure_dir(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        (void)mkdir(path, 0755);
    }
}

static void refresh_sd_space_locked(void)
{
    if (!s_sd_mounted || !s_sd_card) {
        s_sd_total_mb = 0U;
        s_sd_free_mb = 0U;
        return;
    }
    uint64_t tot = 0ULL, fre = 0ULL;
    if (esp_vfs_fat_info(SD_MOUNT_POINT, &tot, &fre) == ESP_OK) {
        s_sd_total_mb = (uint32_t)(tot / (1024ULL * 1024ULL));
        s_sd_free_mb = (uint32_t)(fre / (1024ULL * 1024ULL));
    }
}

static void scan_rec_stats_locked(uint32_t *out_count, uint32_t *out_used_kb)
{
    uint32_t cnt = 0U;
    uint64_t bytes = 0ULL;
    if (s_sd_mounted) {
        DIR *dir = opendir(SD_REC_DIR);
        if (dir) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (ent->d_name[0] == '.') continue;
                size_t nl = strlen(ent->d_name);
                if (nl < 6U || strcasecmp(ent->d_name + nl - 5U, ".ognd") != 0) continue;
                char p[300];
                snprintf(p, sizeof(p), "%s/%s", SD_REC_DIR, ent->d_name);
                struct stat st;
                if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
                    cnt++;
                    bytes += (uint64_t)st.st_size;
                }
            }
            closedir(dir);
        }
    }
    if (out_count) *out_count = cnt;
    if (out_used_kb) *out_used_kb = (uint32_t)(bytes / 1024ULL);
}

/* --- IMA-ADPCM Block Encode / Decode (256 bytes = 505 samples) --- */

static void encode_ognd_block(const int16_t *pcm505, int *io_step_idx, uint8_t *out256)
{
    int32_t predictor = pcm505[0];
    int step_idx = *io_step_idx;
    if (step_idx < 0) step_idx = 0;
    if (step_idx > 88) step_idx = 88;

    out256[0] = (uint8_t)(predictor & 0xFF);
    out256[1] = (uint8_t)((predictor >> 8) & 0xFF);
    out256[2] = (uint8_t)step_idx;
    out256[3] = 0U;

    size_t out_pos = 4U;
    for (size_t i = 1U; i < OGND_BLK_SAMPLES; i += 2U) {
        uint8_t pair = 0U;
        for (int n = 0; n < 2; ++n) {
            int16_t sample = pcm505[i + (size_t)n];
            int32_t diff = (int32_t)sample - predictor;
            uint8_t code = 0U;
            if (diff < 0) {
                code = 8U;
                diff = -diff;
            }
            int32_t step = s_ima_step_table[step_idx];
            int32_t vpdiff = step >> 3;
            if (diff >= step) { code |= 4U; diff -= step; vpdiff += step; }
            step >>= 1;
            if (diff >= step) { code |= 2U; diff -= step; vpdiff += step; }
            step >>= 1;
            if (diff >= step) { code |= 1U; vpdiff += step; }

            if (code & 8U) predictor -= vpdiff;
            else predictor += vpdiff;
            if (predictor > 32767) predictor = 32767;
            if (predictor < -32768) predictor = -32768;

            step_idx += s_ima_index_table[code & 0x0FU];
            if (step_idx < 0) step_idx = 0;
            if (step_idx > 88) step_idx = 88;

            if (n == 0) pair = (uint8_t)(code & 0x0FU);
            else pair |= (uint8_t)((code & 0x0FU) << 4U);
        }
        out256[out_pos++] = pair;
    }
    *io_step_idx = step_idx;
}

size_t convoai_rec_decode_ognd_block(const uint8_t *blk256, int16_t *out_pcm505)
{
    if (!blk256 || !out_pcm505) return 0U;
    int32_t predictor = (int16_t)((uint16_t)blk256[0] | ((uint16_t)blk256[1] << 8U));
    int step_idx = (int)blk256[2];
    if (step_idx < 0) step_idx = 0;
    if (step_idx > 88) step_idx = 88;

    out_pcm505[0] = (int16_t)predictor;
    size_t pos = 1U;
    for (size_t i = 4U; i < OGND_BLK_BYTES && pos < OGND_BLK_SAMPLES; ++i) {
        uint8_t byte = blk256[i];
        for (int n = 0; n < 2 && pos < OGND_BLK_SAMPLES; ++n) {
            uint8_t code = (n == 0) ? (byte & 0x0FU) : ((byte >> 4U) & 0x0FU);
            int32_t step = s_ima_step_table[step_idx];
            int32_t vpdiff = step >> 3;
            if (code & 4U) vpdiff += step;
            if (code & 2U) vpdiff += (step >> 1);
            if (code & 1U) vpdiff += (step >> 2);
            if (code & 8U) predictor -= vpdiff;
            else predictor += vpdiff;
            if (predictor > 32767) predictor = 32767;
            if (predictor < -32768) predictor = -32768;
            step_idx += s_ima_index_table[code & 0x0FU];
            if (step_idx < 0) step_idx = 0;
            if (step_idx > 88) step_idx = 88;
            out_pcm505[pos++] = (int16_t)predictor;
        }
    }
    return pos;
}

/* --- PSRAM Ring Helpers --- */

static uint32_t ring_used(void)
{
    uint32_t h = s_ring_head;
    uint32_t t = s_ring_tail;
    return (h >= t) ? (h - t) : (REC_RING_BYTES - t + h);
}

void convoai_rec_feed_pcm16(const int16_t *pcm16, size_t samples, void *user_ctx)
{
    (void)user_ctx;
    if (!s_rec_active || !s_ring || !pcm16 || samples == 0U) return;
    size_t bytes = samples * sizeof(int16_t);
    const uint8_t *src = (const uint8_t *)pcm16;

    portENTER_CRITICAL(&s_ring_mux);
    uint32_t avail = REC_RING_BYTES - 1U - ring_used();
    if (bytes > avail) {
        bytes = avail & ~1U;
    }
    uint32_t h = s_ring_head;
    uint32_t first = REC_RING_BYTES - h;
    if (first > bytes) first = (uint32_t)bytes;
    memcpy(s_ring + h, src, first);
    if (bytes > first) {
        memcpy(s_ring, src + first, bytes - first);
    }
    s_ring_head = (h + (uint32_t)bytes) % REC_RING_BYTES;
    portEXIT_CRITICAL(&s_ring_mux);
}

static size_t ring_pop(uint8_t *dst, size_t max_bytes)
{
    portENTER_CRITICAL(&s_ring_mux);
    uint32_t used = ring_used();
    if (used > max_bytes) used = (uint32_t)max_bytes;
    used &= ~1U;
    if (used > 0U) {
        uint32_t t = s_ring_tail;
        uint32_t first = REC_RING_BYTES - t;
        if (first > used) first = used;
        memcpy(dst, s_ring + t, first);
        if (used > first) {
            memcpy(dst + first, s_ring, used - first);
        }
        s_ring_tail = (t + used) % REC_RING_BYTES;
    }
    portEXIT_CRITICAL(&s_ring_mux);
    return used;
}

static void write_ognd_header_fd(int fd, uint32_t total_samples, uint32_t data_bytes)
{
    ognd_rec_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, "OGND", 4);
    hdr.version = 1U;
    hdr.codec = 1U;
    hdr.sample_rate = CONVOAI_AUDIO_SAMPLE_RATE_HZ;
    hdr.channels = 1U;
    hdr.block_bytes = OGND_BLK_BYTES;
    hdr.block_samples = OGND_BLK_SAMPLES;
    hdr.total_samples = total_samples;
    hdr.data_bytes = data_bytes;
    if (lseek(fd, 0, SEEK_SET) == 0) {
        (void)write(fd, &hdr, sizeof(hdr));
        (void)lseek(fd, 0, SEEK_END);
    }
}

static void rec_writer_task(void *arg)
{
    (void)arg;
    int16_t acc[OGND_BLK_SAMPLES];
    size_t acc_len = 0U;
    int step_idx = 0;
    uint8_t blk[OGND_BLK_BYTES];
    int64_t last_sync_us = esp_timer_get_time();

    while (!s_rec_stop_req || ring_used() >= 2U) {
        size_t need_bytes = (OGND_BLK_SAMPLES - acc_len) * sizeof(int16_t);
        size_t got = ring_pop((uint8_t *)(acc + acc_len), need_bytes);
        if (got == 0U) {
            if (s_rec_stop_req) break;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        acc_len += got / sizeof(int16_t);
        if (acc_len >= OGND_BLK_SAMPLES) {
            encode_ognd_block(acc, &step_idx, blk);
            if (s_rec_fd >= 0) {
                ssize_t wr = write(s_rec_fd, blk, sizeof(blk));
                if (wr == (ssize_t)sizeof(blk)) {
                    s_rec_samples += OGND_BLK_SAMPLES;
                    s_rec_data_bytes += OGND_BLK_BYTES;
                } else {
                    s_rec_stop_req = true;
                    break;
                }
            }
            acc_len = 0U;

            int64_t now = esp_timer_get_time();
            if (now - last_sync_us >= 5000000LL && s_rec_fd >= 0) {
                write_ognd_header_fd(s_rec_fd, s_rec_samples, s_rec_data_bytes);
                (void)fsync(s_rec_fd);
                last_sync_us = now;
            }
            if ((s_rec_data_bytes / 1024U) >= CONVOAI_REC_QUOTA_KB) {
                ESP_LOGW(TAG, "Recording hit 90MB quota, stopping gracefully");
                s_rec_stop_req = true;
                break;
            }
        }
    }

    if (acc_len > 0U && s_rec_fd >= 0) {
        memset(acc + acc_len, 0, (OGND_BLK_SAMPLES - acc_len) * sizeof(int16_t));
        encode_ognd_block(acc, &step_idx, blk);
        if (write(s_rec_fd, blk, sizeof(blk)) == (ssize_t)sizeof(blk)) {
            s_rec_samples += (uint32_t)acc_len;
            s_rec_data_bytes += OGND_BLK_BYTES;
        }
    }

    if (s_rec_fd >= 0) {
        write_ognd_header_fd(s_rec_fd, s_rec_samples, s_rec_data_bytes);
        (void)fsync(s_rec_fd);
        close(s_rec_fd);
        s_rec_fd = -1;
    }

    convoai_audio_set_local_uplink(NULL);
    s_rec_active = false;
    s_rec_stop_req = false;
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        refresh_sd_space_locked();
        xSemaphoreGive(s_lock);
    }
    ESP_LOGI(TAG, "Recording saved: %s (%lu samples, %lu B)",
             s_rec_name, (unsigned long)s_rec_samples, (unsigned long)s_rec_data_bytes);
    s_rec_task = NULL;
    vTaskDelete(NULL);
}

/* --- Alarms Persistence (TF card + NVS fallback) --- */

static cJSON *build_alarms_array_locked(void)
{
    cJSON *arr = cJSON_CreateArray();
    for (uint8_t i = 0U; i < s_alarm_count; ++i) {
        const convoai_alarm_t *a = &s_alarms[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", (double)a->id);
        cJSON_AddNumberToObject(o, "hour", (double)a->hour);
        cJSON_AddNumberToObject(o, "minute", (double)a->minute);
        cJSON_AddBoolToObject(o, "enabled", a->enabled);
        cJSON_AddStringToObject(o, "repeat", a->repeat);
        cJSON_AddStringToObject(o, "label", a->label);
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

static void persist_alarms_locked(void)
{
    cJSON *arr = build_alarms_array_locked();
    char *txt = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!txt) return;

    if (s_sd_mounted) {
        FILE *fp = fopen(SD_ALARMS_PATH, "wb");
        if (fp) {
            fwrite(txt, 1, strlen(txt), fp);
            fclose(fp);
        }
    }

    nvs_handle_t h;
    if (nvs_open(NVS_ALARMS_NS, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_set_str(h, NVS_ALARMS_KEY, txt);
        (void)nvs_commit(h);
        nvs_close(h);
    }
    free(txt);
}

static void parse_alarms_json_locked(const char *raw)
{
    if (!raw || !raw[0]) return;
    cJSON *arr = cJSON_Parse(raw);
    if (!cJSON_IsArray(arr)) {
        if (arr) cJSON_Delete(arr);
        return;
    }
    s_alarm_count = 0U;
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (s_alarm_count >= CONVOAI_MAX_ALARMS) break;
        const cJSON *jh = cJSON_GetObjectItemCaseSensitive(it, "hour");
        const cJSON *jm = cJSON_GetObjectItemCaseSensitive(it, "minute");
        if (!cJSON_IsNumber(jh) || !cJSON_IsNumber(jm)) continue;
        convoai_alarm_t *a = &s_alarms[s_alarm_count++];
        memset(a, 0, sizeof(*a));
        const cJSON *jid = cJSON_GetObjectItemCaseSensitive(it, "id");
        a->id = (cJSON_IsNumber(jid) && jid->valuedouble >= 1.0)
                    ? (uint32_t)jid->valuedouble : s_next_alarm_id;
        if (a->id >= s_next_alarm_id) s_next_alarm_id = a->id + 1U;
        a->hour = (uint8_t)(((int)jh->valuedouble + 24) % 24);
        a->minute = (uint8_t)(((int)jm->valuedouble + 60) % 60);
        const cJSON *je = cJSON_GetObjectItemCaseSensitive(it, "enabled");
        a->enabled = !cJSON_IsBool(je) || cJSON_IsTrue(je);
        const cJSON *jr = cJSON_GetObjectItemCaseSensitive(it, "repeat");
        snprintf(a->repeat, sizeof(a->repeat), "%s",
                 (cJSON_IsString(jr) && jr->valuestring[0]) ? jr->valuestring : "once");
        const cJSON *jl = cJSON_GetObjectItemCaseSensitive(it, "label");
        snprintf(a->label, sizeof(a->label), "%s",
                 (cJSON_IsString(jl) && jl->valuestring[0]) ? jl->valuestring : "Alarm");
        a->last_fired_yday = -1;
        a->last_fired_min = -1;
    }
    cJSON_Delete(arr);
}

static void load_alarms_locked(void)
{
    if (s_sd_mounted) {
        FILE *fp = fopen(SD_ALARMS_PATH, "rb");
        if (fp) {
            fseek(fp, 0, SEEK_END);
            long sz = ftell(fp);
            fseek(fp, 0, SEEK_SET);
            if (sz > 0 && sz < 4096) {
                char *buf = (char *)calloc(1, (size_t)sz + 1U);
                if (buf) {
                    (void)fread(buf, 1, (size_t)sz, fp);
                    parse_alarms_json_locked(buf);
                    free(buf);
                }
            }
            fclose(fp);
            if (s_alarm_count > 0U) return;
        }
    }

    nvs_handle_t h;
    if (nvs_open(NVS_ALARMS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t need = 0U;
        if (nvs_get_str(h, NVS_ALARMS_KEY, NULL, &need) == ESP_OK && need > 1U && need < 4096U) {
            char *buf = (char *)calloc(1, need);
            if (buf && nvs_get_str(h, NVS_ALARMS_KEY, buf, &need) == ESP_OK) {
                parse_alarms_json_locked(buf);
            }
            free(buf);
        }
        nvs_close(h);
    }
}

/* --- Public API --- */

void convoai_storage_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (!s_ring) {
        s_ring = (uint8_t *)heap_caps_malloc(REC_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = 20000;
    host.flags = SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_DEINIT_ARG;

    sdmmc_slot_config_t slot_cfg = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_cfg.width = BOARD_SDMMC_BUS_WIDTH;
    slot_cfg.clk = (gpio_num_t)BOARD_SDMMC_PIN_CLK;
    slot_cfg.cmd = (gpio_num_t)BOARD_SDMMC_PIN_CMD;
    slot_cfg.d0 = (gpio_num_t)BOARD_SDMMC_PIN_D0;
    slot_cfg.d1 = GPIO_NUM_NC;
    slot_cfg.d2 = GPIO_NUM_NC;
    slot_cfg.d3 = GPIO_NUM_NC;
    slot_cfg.cd = SDMMC_SLOT_NO_CD;
    slot_cfg.wp = SDMMC_SLOT_NO_WP;
    slot_cfg.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 6,
        .allocation_unit_size = 16 * 1024,
        .disk_status_check_enable = true,
    };

    sdmmc_card_t *card = NULL;
    esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot_cfg, &mount_cfg, &card);
    if (err == ESP_OK && card) {
        s_sd_card = card;
        s_sd_mounted = true;
        ensure_dir(SD_ROOT_DIR);
        ensure_dir(SD_CFG_DIR);
        ensure_dir(SD_AUDIO_DIR);
        ensure_dir(SD_REC_DIR);
        refresh_sd_space_locked();
        ESP_LOGI(TAG, "TF Card mounted @ %s (%lu MB total, %lu MB free)",
                 SD_MOUNT_POINT, (unsigned long)s_sd_total_mb, (unsigned long)s_sd_free_mb);
    } else {
        s_sd_card = NULL;
        s_sd_mounted = false;
        ESP_LOGW(TAG, "TF Card not mounted (%s) — continuing in NVS-only mode", esp_err_to_name(err));
    }

    load_alarms_locked();
    xSemaphoreGive(s_lock);
}

void convoai_storage_get_status(convoai_storage_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->sdcard_mounted = s_sd_mounted;
    out->sdcard_total_mb = s_sd_total_mb;
    out->sdcard_free_mb = s_sd_free_mb;
    scan_rec_stats_locked(&out->rec_count, &out->rec_used_kb);
    out->rec_active = s_rec_active;
    if (s_rec_active) {
        int64_t dt = (esp_timer_get_time() - s_rec_start_us) / 1000000LL;
        out->rec_elapsed_s = (dt > 0) ? (uint32_t)dt : 0U;
        snprintf(out->rec_active_name, sizeof(out->rec_active_name), "%s", s_rec_name);
    }
    out->alarm_count = s_alarm_count;
    out->timer_active = s_timer_active;
    out->timer_remaining_s = s_timer_remaining_s;
    snprintf(out->timer_label, sizeof(out->timer_label), "%s", s_timer_label);
    out->ringing = s_ringing;
    snprintf(out->ringing_label, sizeof(out->ringing_label), "%s", s_ringing_label);
    xSemaphoreGive(s_lock);
}

void convoai_storage_add_status_json(cJSON *obj)
{
    if (!obj) return;
    convoai_storage_status_t st;
    convoai_storage_get_status(&st);
    cJSON_AddBoolToObject(obj, "sdcard_mounted", st.sdcard_mounted);
    cJSON_AddNumberToObject(obj, "sdcard_total_mb", (double)st.sdcard_total_mb);
    cJSON_AddNumberToObject(obj, "sdcard_free_mb", (double)st.sdcard_free_mb);
    cJSON_AddNumberToObject(obj, "rec_count", (double)st.rec_count);
    cJSON_AddNumberToObject(obj, "rec_used_kb", (double)st.rec_used_kb);
    cJSON_AddBoolToObject(obj, "recording_active", st.rec_active);
    cJSON_AddNumberToObject(obj, "recording_elapsed_s", (double)st.rec_elapsed_s);
    cJSON_AddStringToObject(obj, "recording_codec", "ima-adpcm-16k");
    cJSON_AddNumberToObject(obj, "alarm_count", (double)st.alarm_count);
    cJSON_AddBoolToObject(obj, "timer_active", st.timer_active);
    cJSON_AddNumberToObject(obj, "timer_remaining_s", (double)st.timer_remaining_s);
    cJSON_AddBoolToObject(obj, "alarm_ringing", st.ringing);
}

bool convoai_rec_is_active(void)
{
    return s_rec_active;
}

esp_err_t convoai_rec_start(char *out_name, size_t out_len)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_sd_mounted) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    if (s_rec_active) {
        if (out_name && out_len) snprintf(out_name, out_len, "%s", s_rec_name);
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    if (!s_ring) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }

    uint32_t cnt = 0U, used_kb = 0U;
    scan_rec_stats_locked(&cnt, &used_kb);
    if (used_kb >= CONVOAI_REC_QUOTA_KB) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }

    time_t now = time(NULL);
    struct tm lt = {0};
    localtime_r(&now, &lt);
    if (lt.tm_year >= 120) {
        snprintf(s_rec_name, sizeof(s_rec_name), "REC_%04d%02d%02d_%02d%02d%02d.ognd",
                 lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                 lt.tm_hour, lt.tm_min, lt.tm_sec);
    } else {
        snprintf(s_rec_name, sizeof(s_rec_name), "REC_%04lu.ognd", (unsigned long)(cnt + 1U));
    }

    char path[128];
    snprintf(path, sizeof(path), "%s/%s", SD_REC_DIR, s_rec_name);
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) {
        xSemaphoreGive(s_lock);
        return ESP_FAIL;
    }
    write_ognd_header_fd(fd, 0U, 0U);

    s_rec_fd = fd;
    s_rec_samples = 0U;
    s_rec_data_bytes = 0U;
    s_rec_start_us = esp_timer_get_time();
    s_ring_head = 0U;
    s_ring_tail = 0U;
    s_rec_stop_req = false;
    s_rec_active = true;

    convoai_audio_set_local_uplink(convoai_rec_feed_pcm16);

    if (xTaskCreatePinnedToCore(rec_writer_task, "convoai_rec", 4096, NULL, 4, &s_rec_task, 1) != pdPASS) {
        convoai_audio_set_local_uplink(NULL);
        s_rec_active = false;
        close(s_rec_fd);
        s_rec_fd = -1;
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }

    if (out_name && out_len) snprintf(out_name, out_len, "%s", s_rec_name);
    xSemaphoreGive(s_lock);
    convoai_audio_play_chime(CONVOAI_CHIME_CONNECT);
    return ESP_OK;
}

esp_err_t convoai_rec_stop(void)
{
    if (!s_rec_active) return ESP_OK;
    s_rec_stop_req = true;
    for (int i = 0; i < 60 && s_rec_active; ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    convoai_audio_play_chime(CONVOAI_CHIME_HANGUP);
    return ESP_OK;
}

static bool is_safe_rec_name(const char *name)
{
    if (!name || !name[0] || strlen(name) > 44U) return false;
    for (const char *p = name; *p; ++p) {
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-' || *p == '.')) return false;
    }
    if (strstr(name, "..") != NULL) return false;
    size_t len = strlen(name);
    return len >= 6U && strcasecmp(name + len - 5U, ".ognd") == 0;
}

bool convoai_rec_resolve_path(const char *name, char *out_path, size_t out_len)
{
    if (!s_sd_mounted || !is_safe_rec_name(name) || !out_path || out_len < 64U) return false;
    snprintf(out_path, out_len, "%s/%s", SD_REC_DIR, name);
    struct stat st;
    return stat(out_path, &st) == 0 && S_ISREG(st.st_mode);
}

bool convoai_rec_inspect_wav_stream(const char *path, uint32_t *out_total_samples, uint32_t *out_total_blocks)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    ognd_rec_hdr_t hdr;
    size_t got = fread(&hdr, 1, sizeof(hdr), fp);
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fclose(fp);
    if (got != sizeof(hdr) || memcmp(hdr.magic, "OGND", 4) != 0 || fsz < (long)OGND_HDR_BYTES) {
        return false;
    }
    uint32_t blocks = (uint32_t)((fsz - (long)OGND_HDR_BYTES) / (long)OGND_BLK_BYTES);
    uint32_t samples = hdr.total_samples > 0U ? hdr.total_samples : blocks * OGND_BLK_SAMPLES;
    if (samples > blocks * OGND_BLK_SAMPLES) samples = blocks * OGND_BLK_SAMPLES;
    if (out_total_samples) *out_total_samples = samples;
    if (out_total_blocks) *out_total_blocks = blocks;
    return blocks > 0U;
}

cJSON *convoai_rec_list_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *files = cJSON_CreateArray();
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        refresh_sd_space_locked();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddBoolToObject(root, "sdcard_mounted", s_sd_mounted);
        cJSON_AddNumberToObject(root, "sdcard_total_mb", (double)s_sd_total_mb);
        cJSON_AddNumberToObject(root, "sdcard_free_mb", (double)s_sd_free_mb);
        cJSON_AddBoolToObject(root, "recording_active", s_rec_active);
        if (s_sd_mounted) {
            DIR *dir = opendir(SD_REC_DIR);
            if (dir) {
                struct dirent *ent;
                while ((ent = readdir(dir)) != NULL) {
                    if (!is_safe_rec_name(ent->d_name)) continue;
                    char p[300];
                    snprintf(p, sizeof(p), "%s/%s", SD_REC_DIR, ent->d_name);
                    struct stat st;
                    if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                    uint32_t samples = 0U, blocks = 0U;
                    (void)convoai_rec_inspect_wav_stream(p, &samples, &blocks);
                    cJSON *item = cJSON_CreateObject();
                    cJSON_AddStringToObject(item, "name", ent->d_name);
                    cJSON_AddNumberToObject(item, "size_bytes", (double)st.st_size);
                    cJSON_AddNumberToObject(item, "duration_s", (double)(samples / CONVOAI_AUDIO_SAMPLE_RATE_HZ));
                    cJSON_AddStringToObject(item, "codec", "ima-adpcm-16k");
                    cJSON_AddItemToArray(files, item);
                }
                closedir(dir);
            }
        }
        xSemaphoreGive(s_lock);
    }
    cJSON_AddItemToObject(root, "files", files);
    return root;
}

esp_err_t convoai_rec_delete(const char *name)
{
    char path[128];
    if (!convoai_rec_resolve_path(name, path, sizeof(path))) return ESP_ERR_NOT_FOUND;
    if (s_rec_active && strcmp(name, s_rec_name) == 0) return ESP_ERR_INVALID_STATE;
    if (unlink(path) != 0) return ESP_FAIL;
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        refresh_sd_space_locked();
        xSemaphoreGive(s_lock);
    }
    return ESP_OK;
}

/* --- Alarms & Timer --- */

esp_err_t convoai_alarm_add(uint8_t hour, uint8_t minute, const char *repeat, const char *label, uint32_t *out_id)
{
    if (!s_lock || hour > 23U || minute > 59U) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_alarm_count >= CONVOAI_MAX_ALARMS) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    convoai_alarm_t *a = &s_alarms[s_alarm_count++];
    memset(a, 0, sizeof(*a));
    a->id = s_next_alarm_id++;
    a->hour = hour;
    a->minute = minute;
    a->enabled = true;
    snprintf(a->repeat, sizeof(a->repeat), "%s", (repeat && repeat[0]) ? repeat : "once");
    snprintf(a->label, sizeof(a->label), "%s", (label && label[0]) ? label : "Alarm");
    a->last_fired_yday = -1;
    a->last_fired_min = -1;
    if (out_id) *out_id = a->id;
    persist_alarms_locked();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t convoai_alarm_delete(uint32_t id)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (id == 0U) {
        s_alarm_count = 0U;
        persist_alarms_locked();
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    bool found = false;
    for (uint8_t i = 0U; i < s_alarm_count; ++i) {
        if (s_alarms[i].id == id) {
            for (uint8_t j = i; j + 1U < s_alarm_count; ++j) {
                s_alarms[j] = s_alarms[j + 1U];
            }
            s_alarm_count--;
            found = true;
            break;
        }
    }
    if (found) persist_alarms_locked();
    xSemaphoreGive(s_lock);
    return found ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t convoai_timer_start(uint32_t duration_s, const char *label)
{
    if (!s_lock || duration_s == 0U || duration_s > 86400U) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_timer_active = true;
    s_timer_remaining_s = duration_s;
    snprintf(s_timer_label, sizeof(s_timer_label), "%s", (label && label[0]) ? label : "Timer");
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

void convoai_timer_cancel(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_timer_active = false;
    s_timer_remaining_s = 0U;
    xSemaphoreGive(s_lock);
}

bool convoai_alarm_dismiss(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool was = s_ringing;
    s_ringing = false;
    s_ringing_label[0] = '\0';
    xSemaphoreGive(s_lock);
    return was;
}

bool convoai_alarm_tick_1s(void)
{
    if (!s_lock) return false;
    bool dirty = false;
    bool play_chime = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (s_timer_active) {
        if (s_timer_remaining_s > 0U) {
            s_timer_remaining_s--;
            dirty = true;
        }
        if (s_timer_remaining_s == 0U) {
            s_timer_active = false;
            s_ringing = true;
            snprintf(s_ringing_label, sizeof(s_ringing_label), "%s",
                     s_timer_label[0] ? s_timer_label : "Timer Done");
            play_chime = true;
            dirty = true;
        }
    }

    time_t now = time(NULL);
    struct tm lt = {0};
    localtime_r(&now, &lt);
    if (lt.tm_year >= 120) {
        int cur_min = lt.tm_hour * 60 + lt.tm_min;
        for (uint8_t i = 0U; i < s_alarm_count; ++i) {
            convoai_alarm_t *a = &s_alarms[i];
            if (!a->enabled) continue;
            if ((int)a->hour == lt.tm_hour && (int)a->minute == lt.tm_min) {
                if (a->last_fired_yday == lt.tm_yday && a->last_fired_min == cur_min) continue;
                if (strcmp(a->repeat, "weekdays") == 0 && (lt.tm_wday == 0 || lt.tm_wday == 6)) continue;
                a->last_fired_yday = lt.tm_yday;
                a->last_fired_min = cur_min;
                if (strcmp(a->repeat, "once") == 0) {
                    a->enabled = false;
                    persist_alarms_locked();
                }
                s_ringing = true;
                snprintf(s_ringing_label, sizeof(s_ringing_label), "%02u:%02u %.38s",
                         (unsigned)a->hour, (unsigned)a->minute, a->label);
                play_chime = true;
                dirty = true;
            }
        }
    }

    if (s_ringing) {
        int64_t now_us = esp_timer_get_time();
        if (play_chime || (now_us - s_last_ring_chime_us >= 3500000LL)) {
            s_last_ring_chime_us = now_us;
            play_chime = true;
        }
    }

    xSemaphoreGive(s_lock);
    if (play_chime) {
        convoai_audio_play_chime(CONVOAI_CHIME_INTERCOM);
    }
    return dirty;
}

cJSON *convoai_alarm_state_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        cJSON_AddItemToObject(root, "alarms", build_alarms_array_locked());
        cJSON *tm = cJSON_CreateObject();
        cJSON_AddBoolToObject(tm, "active", s_timer_active);
        cJSON_AddNumberToObject(tm, "remaining_s", (double)s_timer_remaining_s);
        cJSON_AddStringToObject(tm, "label", s_timer_label);
        cJSON_AddItemToObject(root, "timer", tm);
        cJSON_AddBoolToObject(root, "ringing", s_ringing);
        cJSON_AddStringToObject(root, "ringing_label", s_ringing_label);
        xSemaphoreGive(s_lock);
    }
    return root;
}
