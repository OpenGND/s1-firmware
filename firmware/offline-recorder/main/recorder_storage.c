/**
 * @file recorder_storage.c
 * @brief PocketNote Dual-Tier Storage, PSRAM Ring Writer, Crash-Safe 5s Sync & ADPCM Codec
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "recorder_storage.h"
#include "board_pins.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

static const char *TAG = "pn_storage";

#define SD_MOUNT_POINT          "/sdcard"
#define SD_REC_DIR              "/sdcard/RECORDINGS"
#define FLASH_MOUNT_POINT       "/flashrec"
#define FLASH_PARTITION_LABEL   "emote_gen"

#define RING_BUF_BYTES          (256U * 1024U) /* 8.19s @ 32KB/s in Octal PSRAM */
#define BOUNCE_BUF_BYTES        4096U
#define SYNC_INTERVAL_US        5000000LL      /* 5-second WAV/OGND header + fsync checkpoint */
#define FLASH_MIN_FREE_START_KB 96U
#define FLASH_HARD_RESERVE_KB   20U
#define SD_HARD_RESERVE_KB      512U

/* Packed 32-byte `.ognd` container header for 8KB/s Flash IMA-ADPCM blocks */
typedef struct __attribute__((packed)) {
    char     magic[4];       /* "OGND" */
    uint16_t version;        /* 1 */
    uint16_t codec;          /* 1 = 4-bit IMA-ADPCM 256B seekable blocks */
    uint32_t sample_rate;    /* 16000 */
    uint16_t channels;       /* 1 */
    uint16_t block_bytes;    /* 256 */
    uint16_t block_samples;  /* 505 */
    uint16_t reserved0;      /* 0 */
    uint32_t total_samples;  /* Updated every 5s + on close */
    uint32_t data_bytes;     /* Payload bytes after 32B header */
    uint8_t  reserved1[4];   /* 0 */
} ognd_file_header_t;

_Static_assert(sizeof(ognd_file_header_t) == REC_OGND_HEADER_BYTES, "OGND header must be 32 bytes");

struct rec_wav_reader_s {
    FILE             *fp;
    rec_file_format_t fmt;
    uint32_t          data_offset;
    uint32_t          data_bytes;     /* Total decoded PCM16 bytes */
    uint32_t          total_samples;  /* Total PCM16 samples */
    uint32_t          samples_read;   /* Decoded/read PCM16 samples emitted so far */
    uint32_t          duration_sec;
    /* `.ognd` streaming decode state */
    int16_t           blk_pcm[REC_OGND_BLOCK_SAMPLES];
    size_t            blk_pcm_len;
    size_t            blk_pcm_pos;
    uint32_t          total_blocks;
    uint32_t          next_block_idx;
    uint32_t          raw_data_bytes;
};

/* Standard IMA-ADPCM tables */
static const int8_t s_ima_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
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
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

static SemaphoreHandle_t s_stor_lock = NULL;
static SemaphoreHandle_t s_bm_file_lock = NULL;
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;

static rec_storage_tier_t s_tier = REC_STORAGE_NONE;
static sdmmc_card_t *s_sd_card = NULL;
static bool s_flash_mounted = false;
static uint32_t s_free_kb = 0U;
static uint32_t s_total_kb = 0U;
static uint32_t s_io_refcount = 0U;

/* File index cache (protected by s_stor_lock) */
static rec_file_info_t s_files[REC_MAX_FILES];
static uint32_t s_file_count = 0U;

/* PSRAM ring buffer & internal DMA bounce buffer */
static uint8_t *s_ring_buf = NULL;
static volatile uint32_t s_ring_head = 0U;
static volatile uint32_t s_ring_tail = 0U;
static uint8_t *s_dma_bounce = NULL;

/* Active recording state */
static TaskHandle_t s_writer_task = NULL;
static SemaphoreHandle_t s_writer_done_sem = NULL;
static volatile bool s_rec_active = false;
static volatile bool s_rec_stop_req = false;
static volatile bool s_full_stop_flag = false;

static int s_rec_fd = -1;
static rec_file_format_t s_rec_fmt = REC_FMT_WAV;
static rec_storage_tier_t s_rec_tier = REC_STORAGE_NONE;
static char s_rec_name[48] = "";
static char s_rec_path[96] = "";
static char s_rec_bm_path[96] = "";
static volatile uint32_t s_rec_pushed_samples = 0U;
static uint32_t s_rec_written_samples = 0U;
static uint32_t s_rec_written_bytes = 0U;
static uint32_t s_rec_last_drop_log_ms = 0U;

static int16_t s_blk_acc[REC_OGND_BLOCK_SAMPLES];
static size_t s_blk_acc_len = 0U;
static int32_t s_enc_step_idx = 0;

static uint32_t s_active_bookmarks[REC_MAX_BOOKMARKS];
static uint8_t s_active_bm_count = 0U;

/* -------------------------------------------------------------------------
 * Little-Endian & IMA-ADPCM Codec Helpers
 * ------------------------------------------------------------------------- */
static inline void put_le16(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFU);
    dst[1] = (uint8_t)((v >> 8U) & 0xFFU);
}

static inline void put_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFU);
    dst[1] = (uint8_t)((v >> 8U) & 0xFFU);
    dst[2] = (uint8_t)((v >> 16U) & 0xFFU);
    dst[3] = (uint8_t)((v >> 24U) & 0xFFU);
}

static inline uint16_t get_le16(const uint8_t *src)
{
    return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8U));
}

static inline uint32_t get_le32(const uint8_t *src)
{
    return (uint32_t)src[0] |
           ((uint32_t)src[1] << 8U) |
           ((uint32_t)src[2] << 16U) |
           ((uint32_t)src[3] << 24U);
}

static uint8_t ima_encode_nibble(int16_t sample, int32_t *predictor, int32_t *step_index)
{
    int32_t step = s_ima_step_table[*step_index];
    int32_t diff = (int32_t)sample - *predictor;
    uint8_t nibble = 0U;
    if (diff < 0) {
        nibble = 8U;
        diff = -diff;
    }
    int32_t vpdiff = step >> 3;
    if (diff >= step) {
        nibble |= 4U;
        diff -= step;
        vpdiff += step;
    }
    step >>= 1;
    if (diff >= step) {
        nibble |= 2U;
        diff -= step;
        vpdiff += step;
    }
    step >>= 1;
    if (diff >= step) {
        nibble |= 1U;
        vpdiff += step;
    }
    int32_t pred = *predictor;
    if (nibble & 8U) {
        pred -= vpdiff;
    } else {
        pred += vpdiff;
    }
    if (pred > 32767) pred = 32767;
    if (pred < -32768) pred = -32768;
    *predictor = pred;

    int32_t idx = *step_index + s_ima_index_table[nibble & 0x0FU];
    if (idx < 0) idx = 0;
    if (idx > 88) idx = 88;
    *step_index = idx;
    return nibble;
}

static int16_t ima_decode_nibble(uint8_t nibble, int32_t *predictor, int32_t *step_index)
{
    int32_t step = s_ima_step_table[*step_index];
    int32_t diff = step >> 3;
    if (nibble & 4U) diff += step;
    if (nibble & 2U) diff += step >> 1;
    if (nibble & 1U) diff += step >> 2;
    int32_t pred = *predictor;
    if (nibble & 8U) {
        pred -= diff;
    } else {
        pred += diff;
    }
    if (pred > 32767) pred = 32767;
    if (pred < -32768) pred = -32768;
    *predictor = pred;

    int32_t idx = *step_index + s_ima_index_table[nibble & 0x0FU];
    if (idx < 0) idx = 0;
    if (idx > 88) idx = 88;
    *step_index = idx;
    return (int16_t)pred;
}

static size_t encode_ognd_block(const int16_t *pcm, size_t count, uint8_t out[REC_OGND_BLOCK_BYTES], int32_t *step_idx)
{
    if (!pcm || count == 0U) {
        return 0U;
    }
    if (count > REC_OGND_BLOCK_SAMPLES) {
        count = REC_OGND_BLOCK_SAMPLES;
    }
    int16_t sample0 = pcm[0];
    int32_t pred = (int32_t)sample0;
    if (*step_idx < 0) *step_idx = 0;
    if (*step_idx > 88) *step_idx = 88;

    out[0] = (uint8_t)((uint16_t)sample0 & 0xFFU);
    out[1] = (uint8_t)(((uint16_t)sample0 >> 8U) & 0xFFU);
    out[2] = (uint8_t)(*step_idx);
    out[3] = 0U;

    size_t pos = 4U;
    for (size_t i = 1U; i < count; i += 2U) {
        uint8_t lo = ima_encode_nibble(pcm[i], &pred, step_idx) & 0x0FU;
        int16_t s1 = (i + 1U < count) ? pcm[i + 1U] : pcm[count - 1U];
        uint8_t hi = ima_encode_nibble(s1, &pred, step_idx) & 0x0FU;
        out[pos++] = (uint8_t)(lo | (hi << 4U));
    }
    return pos;
}

static size_t decode_ognd_block(const uint8_t *blk, size_t blk_bytes, int16_t out[REC_OGND_BLOCK_SAMPLES])
{
    if (!blk || blk_bytes < 4U) {
        return 0U;
    }
    int16_t sample0 = (int16_t)get_le16(&blk[0]);
    int32_t pred = (int32_t)sample0;
    int32_t step_idx = (int32_t)blk[2];
    if (step_idx < 0) step_idx = 0;
    if (step_idx > 88) step_idx = 88;

    size_t out_n = 0U;
    out[out_n++] = sample0;
    for (size_t i = 4U; i < blk_bytes && (out_n + 2U) <= REC_OGND_BLOCK_SAMPLES; ++i) {
        uint8_t b = blk[i];
        out[out_n++] = ima_decode_nibble((uint8_t)(b & 0x0FU), &pred, &step_idx);
        out[out_n++] = ima_decode_nibble((uint8_t)((b >> 4U) & 0x0FU), &pred, &step_idx);
    }
    return out_n;
}

static void build_pcm16_wav_header(uint8_t hdr[REC_WAV_HEADER_BYTES], uint32_t data_bytes)
{
    memcpy(&hdr[0], "RIFF", 4);
    put_le32(&hdr[4], 36U + data_bytes);
    memcpy(&hdr[8], "WAVE", 4);
    memcpy(&hdr[12], "fmt ", 4);
    put_le32(&hdr[16], 16U);
    put_le16(&hdr[20], 1U);                       /* PCM */
    put_le16(&hdr[22], 1U);                       /* Mono */
    put_le32(&hdr[24], REC_SAMPLE_RATE_HZ);       /* 16000 Hz */
    put_le32(&hdr[28], REC_SAMPLE_RATE_HZ * 2U);  /* 32000 B/s */
    put_le16(&hdr[32], 2U);                       /* BlockAlign */
    put_le16(&hdr[34], 16U);                      /* 16-bit */
    memcpy(&hdr[36], "data", 4);
    put_le32(&hdr[40], data_bytes);
}

static void build_ognd_header(ognd_file_header_t *hdr, uint32_t total_samples, uint32_t data_bytes)
{
    memset(hdr, 0, sizeof(*hdr));
    memcpy(hdr->magic, "OGND", 4);
    hdr->version = 1U;
    hdr->codec = 1U;
    hdr->sample_rate = REC_SAMPLE_RATE_HZ;
    hdr->channels = 1U;
    hdr->block_bytes = REC_OGND_BLOCK_BYTES;
    hdr->block_samples = REC_OGND_BLOCK_SAMPLES;
    hdr->total_samples = total_samples;
    hdr->data_bytes = data_bytes;
}

/* -------------------------------------------------------------------------
 * Path & Filename Helpers
 * ------------------------------------------------------------------------- */
static void lock_stor(void)
{
    if (s_stor_lock) {
        xSemaphoreTake(s_stor_lock, portMAX_DELAY);
    }
}

static void unlock_stor(void)
{
    if (s_stor_lock) {
        xSemaphoreGive(s_stor_lock);
    }
}

static const char *base_dir_for_tier(rec_storage_tier_t tier)
{
    if (tier == REC_STORAGE_SDCARD) return SD_REC_DIR;
    if (tier == REC_STORAGE_FLASH)  return FLASH_MOUNT_POINT;
    return "";
}

static bool has_ext_ci(const char *name, const char *ext)
{
    if (!name || !ext) return false;
    size_t nlen = strlen(name);
    size_t elen = strlen(ext);
    if (nlen <= elen) return false;
    const char *p = name + (nlen - elen);
    for (size_t i = 0; i < elen; ++i) {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)ext[i])) {
            return false;
        }
    }
    return true;
}

static void make_bm_path(rec_storage_tier_t tier, const char *rec_name, char *out_bm, size_t out_cap)
{
    const char *dir = base_dir_for_tier(tier);
    char stem[48];
    snprintf(stem, sizeof(stem), "%s", rec_name);
    char *dot = strrchr(stem, '.');
    if (dot) {
        *dot = '\0';
    }
    snprintf(out_bm, out_cap, "%s/%s.bm", dir, stem);
}

bool recorder_storage_is_safe_filename(const char *name)
{
    if (!name || !name[0]) {
        return false;
    }
    size_t len = strlen(name);
    if (len >= 46U || name[0] == '.') {
        return false;
    }
    if (strstr(name, "..") != NULL) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    return has_ext_ci(name, ".wav") || has_ext_ci(name, ".ognd");
}

/* -------------------------------------------------------------------------
 * Mount / Unmount & Space Accounting
 * ------------------------------------------------------------------------- */
static void silence_sdmmc_logs(bool silent)
{
    esp_log_level_t lvl = silent ? ESP_LOG_NONE : ESP_LOG_WARN;
    esp_log_level_set("vfs_fat_sdmmc", lvl);
    esp_log_level_set("sdmmc_common", lvl);
    esp_log_level_set("sdmmc_cmd", lvl);
    esp_log_level_set("sdmmc_sd", lvl);
    esp_log_level_set("sdmmc_req", lvl);
    esp_log_level_set("sdmmc_io", lvl);
}

static bool try_mount_sdcard_locked(bool quiet_probe)
{
    if (s_sd_card != NULL) {
        return true;
    }
    if (quiet_probe) {
        silence_sdmmc_logs(true);
    }

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = 20000;
    host.flags = SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_DEINIT_ARG;

    sdmmc_slot_config_t slot_cfg = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_cfg.width = BOARD_SDMMC_BUS_WIDTH; /* 1-bit */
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

    if (quiet_probe) {
        silence_sdmmc_logs(false);
    }

    if (err != ESP_OK || !card) {
        s_sd_card = NULL;
        return false;
    }

    struct stat st;
    if (stat(SD_REC_DIR, &st) != 0) {
        (void)mkdir(SD_REC_DIR, 0755);
    }

    s_sd_card = card;
    ESP_LOGI(TAG, "TF Card mounted @ %s (1-bit SDMMC 20MHz, name='%s', cap=%llu MB)",
             SD_MOUNT_POINT, card->cid.name,
             ((uint64_t)card->csd.capacity * card->csd.sector_size) / (1024ULL * 1024ULL));
    return true;
}

static void unmount_sdcard_locked(void)
{
    if (s_sd_card != NULL) {
        (void)esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_sd_card);
        s_sd_card = NULL;
        ESP_LOGW(TAG, "TF Card unmounted from %s", SD_MOUNT_POINT);
    }
}

static bool mount_flash_spiffs_locked(void)
{
    if (s_flash_mounted) {
        return true;
    }
    esp_vfs_spiffs_conf_t conf = {
        .base_path = FLASH_MOUNT_POINT,
        .partition_label = FLASH_PARTITION_LABEL,
        .max_files = 6,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount SPIFFS '%s': %s", FLASH_PARTITION_LABEL, esp_err_to_name(err));
        return false;
    }
    s_flash_mounted = true;
    size_t tot = 0U, used = 0U;
    if (esp_spiffs_info(FLASH_PARTITION_LABEL, &tot, &used) == ESP_OK) {
        ESP_LOGI(TAG, "Flash fallback SPIFFS '%s' mounted @ %s (%u KB total, %u KB used)",
                 FLASH_PARTITION_LABEL, FLASH_MOUNT_POINT,
                 (unsigned)(tot / 1024U), (unsigned)(used / 1024U));
    }
    return true;
}

static void unmount_flash_spiffs_locked(void)
{
    if (s_flash_mounted) {
        (void)esp_vfs_spiffs_unregister(FLASH_PARTITION_LABEL);
        s_flash_mounted = false;
        ESP_LOGI(TAG, "Flash fallback SPIFFS '%s' unmounted", FLASH_PARTITION_LABEL);
    }
}

static void refresh_free_space_locked(void)
{
    if (s_tier == REC_STORAGE_SDCARD && s_sd_card != NULL) {
        uint64_t tot = 0ULL, fre = 0ULL;
        if (esp_vfs_fat_info(SD_MOUNT_POINT, &tot, &fre) == ESP_OK) {
            s_total_kb = (uint32_t)(tot / 1024ULL);
            s_free_kb = (uint32_t)(fre / 1024ULL);
        }
    } else if (s_tier == REC_STORAGE_FLASH && s_flash_mounted) {
        size_t tot = 0U, used = 0U;
        if (esp_spiffs_info(FLASH_PARTITION_LABEL, &tot, &used) == ESP_OK) {
            s_total_kb = (uint32_t)(tot / 1024U);
            s_free_kb = (tot > used) ? (uint32_t)((tot - used) / 1024U) : 0U;
        }
    } else {
        s_total_kb = 0U;
        s_free_kb = 0U;
    }
}

/* -------------------------------------------------------------------------
 * Bookmarks (.bm) & Metadata Scanner
 * ------------------------------------------------------------------------- */
static void load_bookmarks_for_file(rec_storage_tier_t tier, rec_file_info_t *info)
{
    info->bookmark_count = 0U;
    char bm_path[96];
    make_bm_path(tier, info->name, bm_path, sizeof(bm_path));

    FILE *fp = fopen(bm_path, "rb");
    if (!fp) {
        return;
    }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 4096) {
        fclose(fp);
        return;
    }
    char *buf = (char *)calloc(1, (size_t)fsz + 1U);
    if (!buf) {
        fclose(fp);
        return;
    }
    size_t got = fread(buf, 1, (size_t)fsz, fp);
    fclose(fp);

    cJSON *root = cJSON_ParseWithLength(buf, got);
    free(buf);
    if (!root) {
        return;
    }
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "bookmarks_sec");
    if (cJSON_IsArray(arr)) {
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, arr) {
            if (info->bookmark_count >= REC_MAX_BOOKMARKS) {
                break;
            }
            if (cJSON_IsNumber(it) && it->valuedouble >= 0.0) {
                info->bookmarks_sec[info->bookmark_count++] = (uint32_t)it->valuedouble;
            }
        }
    }
    cJSON_Delete(root);
}

static esp_err_t write_bookmarks_file(const char *bm_path,
                                      const char *rec_name,
                                      const uint32_t *bookmarks,
                                      uint8_t count)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(root, "file", rec_name);
    cJSON *arr = cJSON_CreateArray();
    if (arr) {
        for (uint8_t i = 0U; i < count; ++i) {
            cJSON_AddItemToArray(arr, cJSON_CreateNumber((double)bookmarks[i]));
        }
        cJSON_AddItemToObject(root, "bookmarks_sec", arr);
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        return ESP_ERR_NO_MEM;
    }

    if (s_bm_file_lock) {
        xSemaphoreTake(s_bm_file_lock, portMAX_DELAY);
    }
    int fd = open(bm_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        if (s_bm_file_lock) {
            xSemaphoreGive(s_bm_file_lock);
        }
        cJSON_free(json);
        return ESP_FAIL;
    }
    size_t len = strlen(json);
    ssize_t w = write(fd, json, len);
    (void)fsync(fd);
    close(fd);
    if (s_bm_file_lock) {
        xSemaphoreGive(s_bm_file_lock);
    }
    cJSON_free(json);
    return (w == (ssize_t)len) ? ESP_OK : ESP_FAIL;
}

static void inspect_audio_file(const char *full_path, rec_file_info_t *info)
{
    struct stat st;
    if (stat(full_path, &st) != 0 || st.st_size < 0) {
        return;
    }
    info->size_bytes = (uint32_t)st.st_size;

    FILE *fp = fopen(full_path, "rb");
    if (!fp) {
        return;
    }

    if (info->format == REC_FMT_WAV) {
        uint8_t hdr[REC_WAV_HEADER_BYTES];
        uint32_t data_bytes = 0U;
        if (fread(hdr, 1, sizeof(hdr), fp) == sizeof(hdr) &&
            memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WAVE", 4) == 0) {
            uint32_t hdr_data = get_le32(&hdr[40]);
            uint32_t max_payload = (info->size_bytes > REC_WAV_HEADER_BYTES)
                                       ? (info->size_bytes - REC_WAV_HEADER_BYTES)
                                       : 0U;
            data_bytes = (hdr_data > 0U && hdr_data <= max_payload) ? hdr_data : max_payload;
        } else if (info->size_bytes > REC_WAV_HEADER_BYTES) {
            data_bytes = info->size_bytes - REC_WAV_HEADER_BYTES;
        }
        data_bytes &= ~1U;
        info->total_samples = data_bytes / 2U;
        info->duration_sec = info->total_samples / REC_SAMPLE_RATE_HZ;
    } else {
        ognd_file_header_t hdr;
        uint32_t total_samples = 0U;
        if (fread(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr) &&
            memcmp(hdr.magic, "OGND", 4) == 0) {
            uint32_t raw_payload = (info->size_bytes > REC_OGND_HEADER_BYTES)
                                       ? (info->size_bytes - REC_OGND_HEADER_BYTES)
                                       : 0U;
            if (hdr.total_samples > 0U) {
                total_samples = hdr.total_samples;
            } else if (raw_payload > 0U) {
                uint32_t full_blk = raw_payload / REC_OGND_BLOCK_BYTES;
                uint32_t rem = raw_payload % REC_OGND_BLOCK_BYTES;
                total_samples = full_blk * REC_OGND_BLOCK_SAMPLES;
                if (rem >= 4U) {
                    total_samples += 1U + (rem - 4U) * 2U;
                }
            }
        }
        info->total_samples = total_samples;
        info->duration_sec = total_samples / REC_SAMPLE_RATE_HZ;
    }
    fclose(fp);
}

static int compare_files_desc(const void *a, const void *b)
{
    const rec_file_info_t *fa = (const rec_file_info_t *)a;
    const rec_file_info_t *fb = (const rec_file_info_t *)b;
    /* Sort descending so newest REC_XXXX appears first */
    return strcmp(fb->name, fa->name);
}

static void rescan_files_locked(void)
{
    s_file_count = 0U;
    refresh_free_space_locked();

    if (s_tier == REC_STORAGE_NONE) {
        return;
    }
    const char *dir_path = base_dir_for_tier(s_tier);
    DIR *dir = opendir(dir_path);
    if (!dir) {
        return;
    }

    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL && s_file_count < REC_MAX_FILES) {
        const char *fn = ent->d_name;
        if (fn[0] == '.' || !recorder_storage_is_safe_filename(fn)) {
            continue;
        }
        bool is_wav = has_ext_ci(fn, ".wav");
        bool is_ognd = has_ext_ci(fn, ".ognd");
        if (!is_wav && !is_ognd) {
            continue;
        }

        rec_file_info_t *info = &s_files[s_file_count];
        memset(info, 0, sizeof(*info));
        snprintf(info->name, sizeof(info->name), "%.45s", fn);
        info->format = is_wav ? REC_FMT_WAV : REC_FMT_OGND;

        char full_path[128];
        snprintf(full_path, sizeof(full_path), "%.32s/%.45s", dir_path, info->name);
        inspect_audio_file(full_path, info);
        load_bookmarks_for_file(s_tier, info);
        {
            char txt_path[128];
            const char *dot = strrchr(info->name, '.');
            size_t stem = dot ? (size_t)(dot - info->name) : strlen(info->name);
            if (stem > 40U) stem = 40U;
            snprintf(txt_path, sizeof(txt_path), "%.32s/%.*s.txt", dir_path, (int)stem, info->name);
            struct stat tst;
            info->has_transcript = (stat(txt_path, &tst) == 0 && tst.st_size > 0);
        }
        s_file_count++;
    }
    closedir(dir);

    if (s_file_count > 1U) {
        qsort(s_files, s_file_count, sizeof(rec_file_info_t), compare_files_desc);
    }
}

/* -------------------------------------------------------------------------
 * PSRAM Ring Buffer & Background Disk Writer Task
 * ------------------------------------------------------------------------- */
static uint32_t ring_available_bytes(void)
{
    uint32_t h, t;
    portENTER_CRITICAL(&s_ring_mux);
    h = s_ring_head;
    t = s_ring_tail;
    portEXIT_CRITICAL(&s_ring_mux);
    return (h >= t) ? (h - t) : (RING_BUF_BYTES - t + h);
}

static size_t ring_pop_bytes(uint8_t *dst, size_t max_bytes)
{
    uint32_t h, t;
    portENTER_CRITICAL(&s_ring_mux);
    h = s_ring_head;
    t = s_ring_tail;
    portEXIT_CRITICAL(&s_ring_mux);

    uint32_t avail = (h >= t) ? (h - t) : (RING_BUF_BYTES - t + h);
    size_t n = (avail < max_bytes) ? (size_t)avail : max_bytes;
    n &= ~1U; /* Always keep 16-bit PCM sample alignment */
    if (n == 0U) {
        return 0U;
    }

    size_t first = RING_BUF_BYTES - t;
    if (first > n) first = n;
    memcpy(dst, s_ring_buf + t, first);
    if (n > first) {
        memcpy(dst + first, s_ring_buf, n - first);
    }

    uint32_t next_t = (uint32_t)((t + n) % RING_BUF_BYTES);
    portENTER_CRITICAL(&s_ring_mux);
    s_ring_tail = next_t;
    portEXIT_CRITICAL(&s_ring_mux);
    return n;
}

static void sync_active_header(int fd, rec_file_format_t fmt, uint32_t written_samples, uint32_t written_bytes)
{
    if (fd < 0) {
        return;
    }
    if (lseek(fd, 0, SEEK_SET) == 0) {
        if (fmt == REC_FMT_WAV) {
            uint8_t hdr[REC_WAV_HEADER_BYTES];
            build_pcm16_wav_header(hdr, written_bytes);
            (void)write(fd, hdr, sizeof(hdr));
        } else {
            ognd_file_header_t hdr;
            build_ognd_header(&hdr, written_samples, written_bytes);
            (void)write(fd, &hdr, sizeof(hdr));
        }
        (void)lseek(fd, 0, SEEK_END);
    }
    (void)fsync(fd);
}

static bool write_all_fd(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0U;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w <= 0) {
            return false;
        }
        off += (size_t)w;
    }
    return true;
}

static bool flush_pcm_chunk_to_disk(const uint8_t *pcm_bytes, size_t bytes_len)
{
    if (s_rec_fd < 0 || bytes_len < 2U) {
        return false;
    }
    size_t samples = bytes_len / sizeof(int16_t);

    if (s_rec_fmt == REC_FMT_WAV) {
        if (!write_all_fd(s_rec_fd, pcm_bytes, bytes_len)) {
            return false;
        }
        s_rec_written_bytes += (uint32_t)bytes_len;
        s_rec_written_samples += (uint32_t)samples;
        return true;
    }

    /* Flash `.ognd`: accumulate into 505-sample 256-byte IMA-ADPCM blocks */
    const int16_t *src = (const int16_t *)pcm_bytes;
    size_t idx = 0U;
    while (idx < samples) {
        size_t take = REC_OGND_BLOCK_SAMPLES - s_blk_acc_len;
        if (take > (samples - idx)) {
            take = samples - idx;
        }
        memcpy(&s_blk_acc[s_blk_acc_len], &src[idx], take * sizeof(int16_t));
        s_blk_acc_len += take;
        idx += take;

        if (s_blk_acc_len == REC_OGND_BLOCK_SAMPLES) {
            uint8_t enc[REC_OGND_BLOCK_BYTES];
            size_t bsz = encode_ognd_block(s_blk_acc, REC_OGND_BLOCK_SAMPLES, enc, &s_enc_step_idx);
            if (!write_all_fd(s_rec_fd, enc, bsz)) {
                return false;
            }
            s_rec_written_bytes += (uint32_t)bsz;
            s_rec_written_samples += REC_OGND_BLOCK_SAMPLES;
            s_blk_acc_len = 0U;
        }
    }
    return true;
}

static bool has_storage_headroom_for_write(void)
{
    if (s_rec_tier == REC_STORAGE_FLASH && s_flash_mounted) {
        size_t tot = 0U, used = 0U;
        if (esp_spiffs_info(FLASH_PARTITION_LABEL, &tot, &used) == ESP_OK) {
            size_t free_b = (tot > used) ? (tot - used) : 0U;
            if (free_b < (FLASH_HARD_RESERVE_KB * 1024U)) {
                return false;
            }
        }
    } else if (s_rec_tier == REC_STORAGE_SDCARD && s_sd_card != NULL) {
        /* Check card space periodically at 5s checkpoint */
        uint64_t tot = 0ULL, fre = 0ULL;
        if (esp_vfs_fat_info(SD_MOUNT_POINT, &tot, &fre) == ESP_OK) {
            if (fre < (uint64_t)SD_HARD_RESERVE_KB * 1024ULL) {
                return false;
            }
        } else {
            return false;
        }
    }
    return true;
}

static void storage_writer_task(void *arg)
{
    (void)arg;
    int64_t last_sync_us = 0;

    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(120));

        if (!s_rec_active || s_rec_fd < 0) {
            continue;
        }

        last_sync_us = esp_timer_get_time();

        while (s_rec_active) {
            uint32_t avail = ring_available_bytes();
            bool stopping = s_rec_stop_req;

            if (avail >= 2048U || (stopping && avail >= 2U)) {
                size_t got = ring_pop_bytes(s_dma_bounce, BOUNCE_BUF_BYTES);
                if (got >= 2U) {
                    if (!flush_pcm_chunk_to_disk(s_dma_bounce, got)) {
                        ESP_LOGE(TAG, "Disk write error; safely finalizing recording!");
                        s_full_stop_flag = true;
                        s_rec_stop_req = true;
                        break;
                    }
                }
                if (s_rec_tier == REC_STORAGE_FLASH && !has_storage_headroom_for_write()) {
                    ESP_LOGW(TAG, "Flash 1MB capsule full; safely stopping & finalizing OGND!");
                    s_full_stop_flag = true;
                    s_rec_stop_req = true;
                    break;
                }
                if (ring_available_bytes() >= 2048U) {
                    continue;
                }
            }

            if (stopping && ring_available_bytes() < 2U) {
                break;
            }

            int64_t now_us = esp_timer_get_time();
            if ((now_us - last_sync_us) >= SYNC_INTERVAL_US) {
                sync_active_header(s_rec_fd, s_rec_fmt, s_rec_written_samples, s_rec_written_bytes);
                last_sync_us = now_us;
                if (!has_storage_headroom_for_write()) {
                    ESP_LOGW(TAG, "Storage reserve threshold reached; safely stopping recording!");
                    s_full_stop_flag = true;
                    s_rec_stop_req = true;
                    break;
                }
                lock_stor();
                refresh_free_space_locked();
                unlock_stor();
            }

            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(60));
        }

        /* Flush trailing OGND partial block (if any) */
        if (s_rec_fmt == REC_FMT_OGND && s_blk_acc_len > 0U && s_rec_fd >= 0) {
            uint8_t enc[REC_OGND_BLOCK_BYTES];
            size_t bsz = encode_ognd_block(s_blk_acc, s_blk_acc_len, enc, &s_enc_step_idx);
            if (bsz > 0U && write_all_fd(s_rec_fd, enc, bsz)) {
                s_rec_written_bytes += (uint32_t)bsz;
                s_rec_written_samples += (uint32_t)s_blk_acc_len;
            }
            s_blk_acc_len = 0U;
        }

        if (s_rec_fd >= 0) {
            sync_active_header(s_rec_fd, s_rec_fmt, s_rec_written_samples, s_rec_written_bytes);
            close(s_rec_fd);
            s_rec_fd = -1;
        }

        if (s_active_bm_count > 0U && s_rec_bm_path[0] != '\0') {
            (void)write_bookmarks_file(s_rec_bm_path, s_rec_name, s_active_bookmarks, s_active_bm_count);
        }

        uint32_t final_sec = s_rec_written_samples / REC_SAMPLE_RATE_HZ;
        ESP_LOGI(TAG, "Recording finalized: '%s' (%lu samples, %lu payload B, %lus, %u bookmarks)",
                 s_rec_name, (unsigned long)s_rec_written_samples,
                 (unsigned long)s_rec_written_bytes, (unsigned long)final_sec,
                 (unsigned)s_active_bm_count);

        lock_stor();
        s_rec_active = false;
        s_rec_stop_req = false;
        rescan_files_locked();
        unlock_stor();

        if (s_writer_done_sem) {
            xSemaphoreGive(s_writer_done_sem);
        }
    }
}

/* -------------------------------------------------------------------------
 * Public Lifecycle & Recording API
 * ------------------------------------------------------------------------- */
esp_err_t recorder_storage_init(void)
{
    if (!s_stor_lock) {
        s_stor_lock = xSemaphoreCreateMutex();
    }
    if (!s_bm_file_lock) {
        s_bm_file_lock = xSemaphoreCreateMutex();
    }
    if (!s_writer_done_sem) {
        s_writer_done_sem = xSemaphoreCreateBinary();
    }
    if (!s_ring_buf) {
        s_ring_buf = (uint8_t *)heap_caps_malloc(RING_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_ring_buf) {
            ESP_LOGE(TAG, "Failed to allocate 256KB PSRAM ring buffer!");
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_dma_bounce) {
        s_dma_bounce = (uint8_t *)heap_caps_malloc(BOUNCE_BUF_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        if (!s_dma_bounce) {
            s_dma_bounce = (uint8_t *)malloc(BOUNCE_BUF_BYTES);
        }
        if (!s_dma_bounce) {
            return ESP_ERR_NO_MEM;
        }
    }

    lock_stor();
    if (try_mount_sdcard_locked(false)) {
        s_tier = REC_STORAGE_SDCARD;
    } else if (mount_flash_spiffs_locked()) {
        s_tier = REC_STORAGE_FLASH;
    } else {
        s_tier = REC_STORAGE_NONE;
    }
    rescan_files_locked();
    unlock_stor();

    if (!s_writer_task) {
        BaseType_t ok = xTaskCreate(storage_writer_task, "pn_stor_wr", 4096, NULL, 5, &s_writer_task);
        if (ok != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    return (s_tier != REC_STORAGE_NONE) ? ESP_OK : ESP_FAIL;
}

void recorder_storage_probe_hotplug(void)
{
    lock_stor();
    if (s_rec_active || s_io_refcount > 0U) {
        unlock_stor();
        return;
    }

    if (s_tier == REC_STORAGE_SDCARD && s_sd_card != NULL) {
        if (sdmmc_get_status(s_sd_card) != ESP_OK) {
            ESP_LOGW(TAG, "TF Card removed; falling back to /flashrec");
            unmount_sdcard_locked();
            if (mount_flash_spiffs_locked()) {
                s_tier = REC_STORAGE_FLASH;
            } else {
                s_tier = REC_STORAGE_NONE;
            }
            rescan_files_locked();
        } else {
            refresh_free_space_locked();
        }
    } else {
        if (try_mount_sdcard_locked(true)) {
            unmount_flash_spiffs_locked();
            s_tier = REC_STORAGE_SDCARD;
            rescan_files_locked();
        } else if (s_tier == REC_STORAGE_FLASH) {
            refresh_free_space_locked();
        }
    }
    unlock_stor();
}

void recorder_storage_rescan(void)
{
    lock_stor();
    rescan_files_locked();
    unlock_stor();
}

const char *recorder_storage_tier_str(rec_storage_tier_t tier)
{
    switch (tier) {
        case REC_STORAGE_SDCARD: return "sdcard";
        case REC_STORAGE_FLASH:  return "flash";
        default:                 return "none";
    }
}

void recorder_storage_get_status(rec_storage_status_t *out_status)
{
    if (!out_status) return;
    memset(out_status, 0, sizeof(*out_status));
    lock_stor();
    out_status->tier = s_tier;
    out_status->free_kb = s_free_kb;
    out_status->total_kb = s_total_kb;
    out_status->recording = s_rec_active;
    out_status->storage_full_stop = s_full_stop_flag;
    snprintf(out_status->active_file, sizeof(out_status->active_file), "%s", s_rec_name);
    out_status->active_sec = s_rec_active ? (s_rec_pushed_samples / REC_SAMPLE_RATE_HZ) : 0U;
    out_status->active_bookmarks_count = s_active_bm_count;
    for (uint8_t i = 0U; i < s_active_bm_count && i < REC_MAX_BOOKMARKS; ++i) {
        out_status->active_bookmarks_sec[i] = s_active_bookmarks[i];
    }
    out_status->file_count = s_file_count;
    unlock_stor();
}

size_t recorder_storage_copy_file_list(rec_file_info_t *out_files, size_t max_files)
{
    if (!out_files || max_files == 0U) return 0U;
    lock_stor();
    size_t n = (s_file_count < max_files) ? s_file_count : max_files;
    if (n > 0U) {
        memcpy(out_files, s_files, n * sizeof(rec_file_info_t));
    }
    unlock_stor();
    return n;
}

bool recorder_storage_find_file(const char *name, rec_file_info_t *out_info)
{
    if (!name || !name[0]) return false;
    bool found = false;
    lock_stor();
    for (uint32_t i = 0U; i < s_file_count; ++i) {
        if (strcmp(s_files[i].name, name) == 0) {
            if (out_info) {
                *out_info = s_files[i];
            }
            found = true;
            break;
        }
    }
    unlock_stor();
    return found;
}

static uint32_t next_recording_index_locked(void)
{
    uint32_t max_idx = 0U;
    for (uint32_t i = 0U; i < s_file_count; ++i) {
        unsigned idx = 0U;
        if (sscanf(s_files[i].name, "REC_%u", &idx) == 1 && idx > max_idx) {
            max_idx = (uint32_t)idx;
        }
    }
    return max_idx + 1U;
}

static void evict_oldest_flash_if_needed_locked(void)
{
    if (s_tier != REC_STORAGE_FLASH || !s_flash_mounted) {
        return;
    }
    for (;;) {
        refresh_free_space_locked();
        if (s_free_kb >= FLASH_MIN_FREE_START_KB || s_file_count == 0U) {
            break;
        }
        /* `s_files` is sorted newest-first, so oldest is at index `s_file_count - 1` */
        const char *oldest = s_files[s_file_count - 1U].name;
        char fpath[96];
        char bmpath[96];
        snprintf(fpath, sizeof(fpath), "%s/%s", FLASH_MOUNT_POINT, oldest);
        make_bm_path(REC_STORAGE_FLASH, oldest, bmpath, sizeof(bmpath));
        ESP_LOGW(TAG, "Flash capsule rolling eviction: removing oldest '%s' (%lu KB free)",
                 oldest, (unsigned long)s_free_kb);
        (void)unlink(fpath);
        (void)unlink(bmpath);
        rescan_files_locked();
    }
}

esp_err_t recorder_storage_start_recording(char *out_name, size_t out_name_cap)
{
    lock_stor();
    if (s_rec_active) {
        unlock_stor();
        return ESP_ERR_INVALID_STATE;
    }

    /* Quick hotplug check before starting in case TF card was just inserted */
    if (s_tier != REC_STORAGE_SDCARD && s_io_refcount == 0U) {
        if (try_mount_sdcard_locked(true)) {
            unmount_flash_spiffs_locked();
            s_tier = REC_STORAGE_SDCARD;
            rescan_files_locked();
        }
    }

    if (s_tier == REC_STORAGE_NONE) {
        unlock_stor();
        return ESP_ERR_NOT_FOUND;
    }

    if (s_tier == REC_STORAGE_FLASH) {
        evict_oldest_flash_if_needed_locked();
        refresh_free_space_locked();
        if (s_free_kb < FLASH_HARD_RESERVE_KB) {
            unlock_stor();
            return ESP_ERR_NO_MEM;
        }
    } else {
        refresh_free_space_locked();
        if (s_free_kb < SD_HARD_RESERVE_KB) {
            unlock_stor();
            return ESP_ERR_NO_MEM;
        }
    }

    uint32_t next_idx = next_recording_index_locked();
    /* v2.0.0: Default to 8KB/s IMA-ADPCM `.ognd` on TF card (~8.5h on 256MB, 4x faster LAN sync) */
    rec_file_format_t fmt = REC_FMT_OGND;
    snprintf(s_rec_name, sizeof(s_rec_name), "REC_%04lu.%s",
             (unsigned long)next_idx, (fmt == REC_FMT_WAV) ? "wav" : "ognd");
    snprintf(s_rec_path, sizeof(s_rec_path), "%s/%s", base_dir_for_tier(s_tier), s_rec_name);
    make_bm_path(s_tier, s_rec_name, s_rec_bm_path, sizeof(s_rec_bm_path));

    int fd = open(s_rec_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        ESP_LOGE(TAG, "Failed to open '%s' for recording (errno=%d)", s_rec_path, errno);
        if (s_tier == REC_STORAGE_SDCARD) {
            /* Card may have been yanked; fall back to Flash immediately! */
            unmount_sdcard_locked();
            if (mount_flash_spiffs_locked()) {
                s_tier = REC_STORAGE_FLASH;
                rescan_files_locked();
                evict_oldest_flash_if_needed_locked();
                next_idx = next_recording_index_locked();
                fmt = REC_FMT_OGND;
                snprintf(s_rec_name, sizeof(s_rec_name), "REC_%04lu.ognd", (unsigned long)next_idx);
                snprintf(s_rec_path, sizeof(s_rec_path), "%s/%s", FLASH_MOUNT_POINT, s_rec_name);
                make_bm_path(REC_STORAGE_FLASH, s_rec_name, s_rec_bm_path, sizeof(s_rec_bm_path));
                fd = open(s_rec_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
            }
        }
        if (fd < 0) {
            s_rec_name[0] = '\0';
            unlock_stor();
            return ESP_FAIL;
        }
    }

    /* Write placeholder header & sync */
    bool hdr_ok = false;
    if (fmt == REC_FMT_WAV) {
        uint8_t hdr[REC_WAV_HEADER_BYTES];
        build_pcm16_wav_header(hdr, 0U);
        hdr_ok = write_all_fd(fd, hdr, sizeof(hdr));
    } else {
        ognd_file_header_t hdr;
        build_ognd_header(&hdr, 0U, 0U);
        hdr_ok = write_all_fd(fd, (const uint8_t *)&hdr, sizeof(hdr));
    }
    if (!hdr_ok) {
        close(fd);
        (void)unlink(s_rec_path);
        s_rec_name[0] = '\0';
        unlock_stor();
        return ESP_FAIL;
    }
    (void)fsync(fd);

    portENTER_CRITICAL(&s_ring_mux);
    s_ring_head = 0U;
    s_ring_tail = 0U;
    portEXIT_CRITICAL(&s_ring_mux);

    s_rec_fd = fd;
    s_rec_fmt = fmt;
    s_rec_tier = s_tier;
    s_rec_pushed_samples = 0U;
    s_rec_written_samples = 0U;
    s_rec_written_bytes = 0U;
    s_blk_acc_len = 0U;
    s_enc_step_idx = 0;
    s_active_bm_count = 0U;
    s_full_stop_flag = false;
    s_rec_stop_req = false;
    s_rec_active = true;

    if (s_writer_done_sem) {
        (void)xSemaphoreTake(s_writer_done_sem, 0);
    }

    if (out_name && out_name_cap > 0U) {
        snprintf(out_name, out_name_cap, "%s", s_rec_name);
    }
    unlock_stor();

    if (s_writer_task) {
        xTaskNotifyGive(s_writer_task);
    }
    ESP_LOGI(TAG, "Recording started: '%s' (tier=%s, fmt=%s)",
             s_rec_name, recorder_storage_tier_str(s_rec_tier),
             (fmt == REC_FMT_WAV) ? "PCM16_WAV" : "IMA_ADPCM_OGND");
    return ESP_OK;
}

void recorder_storage_push_pcm(const int16_t *samples, size_t count)
{
    if (!s_rec_active || s_rec_stop_req || !s_ring_buf || !samples || count == 0U) {
        return;
    }

    const uint8_t *src = (const uint8_t *)samples;
    size_t bytes = count * sizeof(int16_t);

    uint32_t h, t;
    portENTER_CRITICAL(&s_ring_mux);
    h = s_ring_head;
    t = s_ring_tail;
    portEXIT_CRITICAL(&s_ring_mux);

    uint32_t used = (h >= t) ? (h - t) : (RING_BUF_BYTES - t + h);
    uint32_t free_sp = (RING_BUF_BYTES - 2U) - used;
    if (bytes > free_sp) {
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
        if (now_ms - s_rec_last_drop_log_ms > 2000U) {
            ESP_LOGW(TAG, "PSRAM ring buffer saturated; dropping %u B", (unsigned)(bytes - free_sp));
            s_rec_last_drop_log_ms = now_ms;
        }
        bytes = free_sp & ~1U;
        if (bytes == 0U) {
            return;
        }
    }

    size_t first = RING_BUF_BYTES - h;
    if (first > bytes) first = bytes;
    memcpy(s_ring_buf + h, src, first);
    if (bytes > first) {
        memcpy(s_ring_buf, src + first, bytes - first);
    }

    uint32_t next_h = (uint32_t)((h + bytes) % RING_BUF_BYTES);
    portENTER_CRITICAL(&s_ring_mux);
    s_ring_head = next_h;
    s_rec_pushed_samples += (uint32_t)(bytes / sizeof(int16_t));
    portEXIT_CRITICAL(&s_ring_mux);

    if (s_writer_task && (used + bytes) >= 2048U) {
        xTaskNotifyGive(s_writer_task);
    }
}

esp_err_t recorder_storage_add_bookmark(uint32_t *out_sec, uint8_t *out_count)
{
    lock_stor();
    if (!s_rec_active) {
        unlock_stor();
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t sec = s_rec_pushed_samples / REC_SAMPLE_RATE_HZ;
    if (s_active_bm_count > 0U && s_active_bookmarks[s_active_bm_count - 1U] == sec) {
        /* Same second already marked; treat as idempotent success */
        if (out_sec) *out_sec = sec;
        if (out_count) *out_count = s_active_bm_count;
        unlock_stor();
        return ESP_OK;
    }
    if (s_active_bm_count >= REC_MAX_BOOKMARKS) {
        unlock_stor();
        return ESP_ERR_NO_MEM;
    }

    s_active_bookmarks[s_active_bm_count++] = sec;
    uint32_t copy_bm[REC_MAX_BOOKMARKS];
    uint8_t copy_cnt = s_active_bm_count;
    memcpy(copy_bm, s_active_bookmarks, copy_cnt * sizeof(uint32_t));
    char bm_path[96];
    char rname[48];
    snprintf(bm_path, sizeof(bm_path), "%s", s_rec_bm_path);
    snprintf(rname, sizeof(rname), "%s", s_rec_name);
    if (out_sec) *out_sec = sec;
    if (out_count) *out_count = copy_cnt;
    unlock_stor();

    esp_err_t err = write_bookmarks_file(bm_path, rname, copy_bm, copy_cnt);
    ESP_LOGI(TAG, "Bookmark #%u marked at %lus (%s)", (unsigned)copy_cnt, (unsigned long)sec, bm_path);
    return err;
}

esp_err_t recorder_storage_stop_recording(char *out_saved_name,
                                          size_t out_cap,
                                          uint32_t *out_duration_sec)
{
    if (!s_rec_active) {
        return ESP_ERR_INVALID_STATE;
    }

    char saved_copy[48];
    lock_stor();
    snprintf(saved_copy, sizeof(saved_copy), "%s", s_rec_name);
    uint32_t est_sec = s_rec_pushed_samples / REC_SAMPLE_RATE_HZ;
    s_rec_stop_req = true;
    unlock_stor();

    if (s_writer_task) {
        xTaskNotifyGive(s_writer_task);
    }

    if (s_writer_done_sem) {
        if (xSemaphoreTake(s_writer_done_sem, pdMS_TO_TICKS(15000)) != pdTRUE) {
            ESP_LOGE(TAG, "Timed out waiting for storage writer drain!");
        }
    }

    lock_stor();
    if (s_rec_written_samples > 0U) {
        est_sec = s_rec_written_samples / REC_SAMPLE_RATE_HZ;
    }
    s_rec_name[0] = '\0';
    s_active_bm_count = 0U;
    unlock_stor();

    if (out_saved_name && out_cap > 0U) {
        snprintf(out_saved_name, out_cap, "%s", saved_copy);
    }
    if (out_duration_sec) {
        *out_duration_sec = est_sec;
    }
    return ESP_OK;
}

bool recorder_storage_consume_full_stop_flag(void)
{
    bool v = s_full_stop_flag;
    s_full_stop_flag = false;
    return v;
}

esp_err_t recorder_storage_delete_file(const char *name)
{
    if (!recorder_storage_is_safe_filename(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock_stor();
    if (s_rec_active && strcmp(s_rec_name, name) == 0) {
        unlock_stor();
        return ESP_ERR_INVALID_STATE;
    }
    if (s_tier == REC_STORAGE_NONE) {
        unlock_stor();
        return ESP_ERR_NOT_FOUND;
    }

    char full_path[128];
    char bm_path[128];
    char txt_path[128];
    snprintf(full_path, sizeof(full_path), "%s/%s", base_dir_for_tier(s_tier), name);
    make_bm_path(s_tier, name, bm_path, sizeof(bm_path));
    {
        const char *dot = strrchr(name, '.');
        size_t stem = dot ? (size_t)(dot - name) : strlen(name);
        if (stem > 40U) stem = 40U;
        snprintf(txt_path, sizeof(txt_path), "%s/%.*s.txt", base_dir_for_tier(s_tier), (int)stem, name);
    }

    int rc = unlink(full_path);
    (void)unlink(bm_path);
    (void)unlink(txt_path);
    rescan_files_locked();
    unlock_stor();

    if (rc != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "Deleted recording '%s'", name);
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * Streaming WAV / OGND Reader (HTTP Chunked Export & Local Speaker Playback)
 * ------------------------------------------------------------------------- */
rec_wav_reader_t *recorder_storage_open_wav_stream(const char *name,
                                                   uint32_t *out_wav_total_bytes,
                                                   uint32_t *out_data_bytes,
                                                   uint32_t *out_duration_sec)
{
    if (!recorder_storage_is_safe_filename(name)) {
        return NULL;
    }

    lock_stor();
    if (s_rec_active && strcmp(s_rec_name, name) == 0) {
        unlock_stor();
        return NULL;
    }
    if (s_tier == REC_STORAGE_NONE) {
        unlock_stor();
        return NULL;
    }

    char full_path[128];
    snprintf(full_path, sizeof(full_path), "%s/%s", base_dir_for_tier(s_tier), name);
    struct stat st;
    if (stat(full_path, &st) != 0 || st.st_size <= 0) {
        unlock_stor();
        return NULL;
    }
    uint32_t fsize = (uint32_t)st.st_size;

    FILE *fp = fopen(full_path, "rb");
    if (!fp) {
        unlock_stor();
        return NULL;
    }

    rec_wav_reader_t *r = (rec_wav_reader_t *)calloc(1, sizeof(rec_wav_reader_t));
    if (!r) {
        fclose(fp);
        unlock_stor();
        return NULL;
    }
    r->fp = fp;
    r->fmt = has_ext_ci(name, ".ognd") ? REC_FMT_OGND : REC_FMT_WAV;

    if (r->fmt == REC_FMT_WAV) {
        uint8_t hdr[REC_WAV_HEADER_BYTES];
        if (fsize <= REC_WAV_HEADER_BYTES || fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
            fclose(fp);
            free(r);
            unlock_stor();
            return NULL;
        }
        uint32_t max_payload = fsize - REC_WAV_HEADER_BYTES;
        uint32_t hdr_data = (memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WAVE", 4) == 0)
                                ? get_le32(&hdr[40])
                                : 0U;
        uint32_t eff_data = (hdr_data > 0U && hdr_data <= max_payload) ? hdr_data : max_payload;
        eff_data &= ~1U;
        r->data_offset = REC_WAV_HEADER_BYTES;
        r->data_bytes = eff_data;
        r->total_samples = eff_data / 2U;
        r->duration_sec = r->total_samples / REC_SAMPLE_RATE_HZ;
    } else {
        ognd_file_header_t hdr;
        if (fsize <= REC_OGND_HEADER_BYTES || fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr) ||
            memcmp(hdr.magic, "OGND", 4) != 0) {
            fclose(fp);
            free(r);
            unlock_stor();
            return NULL;
        }
        uint32_t raw_payload = fsize - REC_OGND_HEADER_BYTES;
        uint32_t total_samples = hdr.total_samples;
        if (total_samples == 0U && raw_payload > 0U) {
            uint32_t full_blk = raw_payload / REC_OGND_BLOCK_BYTES;
            uint32_t rem = raw_payload % REC_OGND_BLOCK_BYTES;
            total_samples = full_blk * REC_OGND_BLOCK_SAMPLES;
            if (rem >= 4U) {
                total_samples += 1U + (rem - 4U) * 2U;
            }
        }
        r->data_offset = REC_OGND_HEADER_BYTES;
        r->raw_data_bytes = raw_payload;
        r->total_blocks = (raw_payload + REC_OGND_BLOCK_BYTES - 1U) / REC_OGND_BLOCK_BYTES;
        r->total_samples = total_samples;
        r->data_bytes = total_samples * 2U;
        r->duration_sec = total_samples / REC_SAMPLE_RATE_HZ;
    }

    s_io_refcount++;
    unlock_stor();

    if (out_wav_total_bytes) *out_wav_total_bytes = REC_WAV_HEADER_BYTES + r->data_bytes;
    if (out_data_bytes)      *out_data_bytes = r->data_bytes;
    if (out_duration_sec)    *out_duration_sec = r->duration_sec;
    return r;
}

void recorder_storage_build_wav_header(const rec_wav_reader_t *r, uint8_t out_hdr44[44])
{
    if (!out_hdr44) return;
    build_pcm16_wav_header(out_hdr44, r ? r->data_bytes : 0U);
}

int recorder_storage_read_wav_pcm_bytes(rec_wav_reader_t *r, uint8_t *out_pcm, size_t max_bytes)
{
    if (!r || !r->fp || !out_pcm || max_bytes < 2U) {
        return -1;
    }
    if (r->samples_read >= r->total_samples) {
        return 0;
    }

    size_t max_samples = max_bytes / sizeof(int16_t);
    uint32_t rem_samples = r->total_samples - r->samples_read;
    if (max_samples > rem_samples) {
        max_samples = rem_samples;
    }

    if (r->fmt == REC_FMT_WAV) {
        size_t got = fread(out_pcm, 1, max_samples * sizeof(int16_t), r->fp);
        got &= ~1U;
        r->samples_read += (uint32_t)(got / sizeof(int16_t));
        return (int)got;
    }

    /* Decode `.ognd` blocks transparently to PCM16 */
    int16_t *dst = (int16_t *)out_pcm;
    size_t produced = 0U;

    while (produced < max_samples) {
        if (r->blk_pcm_pos >= r->blk_pcm_len) {
            if (r->next_block_idx >= r->total_blocks) {
                break;
            }
            uint8_t blk[REC_OGND_BLOCK_BYTES];
            size_t want_b = REC_OGND_BLOCK_BYTES;
            uint32_t off_in_raw = r->next_block_idx * REC_OGND_BLOCK_BYTES;
            if (off_in_raw + want_b > r->raw_data_bytes) {
                want_b = (r->raw_data_bytes > off_in_raw) ? (r->raw_data_bytes - off_in_raw) : 0U;
            }
            if (want_b < 4U) {
                break;
            }
            size_t got_b = fread(blk, 1, want_b, r->fp);
            if (got_b < 4U) {
                break;
            }
            r->blk_pcm_len = decode_ognd_block(blk, got_b, r->blk_pcm);
            r->blk_pcm_pos = 0U;
            r->next_block_idx++;
            if (r->blk_pcm_len == 0U) {
                break;
            }
        }

        size_t avail = r->blk_pcm_len - r->blk_pcm_pos;
        size_t take = max_samples - produced;
        if (take > avail) take = avail;
        memcpy(&dst[produced], &r->blk_pcm[r->blk_pcm_pos], take * sizeof(int16_t));
        r->blk_pcm_pos += take;
        produced += take;
        r->samples_read += (uint32_t)take;
    }

    return (int)(produced * sizeof(int16_t));
}

esp_err_t recorder_storage_seek_wav_sec(rec_wav_reader_t *r, uint32_t target_sec)
{
    if (!r || !r->fp) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t target_sample = (uint64_t)target_sec * (uint64_t)REC_SAMPLE_RATE_HZ;
    if (target_sample >= r->total_samples) {
        target_sample = (r->total_samples > 0U) ? (r->total_samples - 1U) : 0U;
    }

    if (r->fmt == REC_FMT_WAV) {
        long foff = (long)(r->data_offset + target_sample * sizeof(int16_t));
        if (fseek(r->fp, foff, SEEK_SET) != 0) {
            return ESP_FAIL;
        }
        r->samples_read = (uint32_t)target_sample;
        return ESP_OK;
    }

    uint32_t blk_idx = (uint32_t)(target_sample / REC_OGND_BLOCK_SAMPLES);
    uint32_t in_blk_sample = (uint32_t)(target_sample % REC_OGND_BLOCK_SAMPLES);
    if (blk_idx >= r->total_blocks) {
        blk_idx = (r->total_blocks > 0U) ? (r->total_blocks - 1U) : 0U;
        in_blk_sample = 0U;
    }

    long foff = (long)(r->data_offset + blk_idx * REC_OGND_BLOCK_BYTES);
    if (fseek(r->fp, foff, SEEK_SET) != 0) {
        return ESP_FAIL;
    }
    r->next_block_idx = blk_idx;
    r->blk_pcm_len = 0U;
    r->blk_pcm_pos = 0U;
    r->samples_read = blk_idx * REC_OGND_BLOCK_SAMPLES;

    /* Decode target block and advance to intra-block offset */
    uint8_t blk[REC_OGND_BLOCK_BYTES];
    size_t want_b = REC_OGND_BLOCK_BYTES;
    uint32_t off_in_raw = blk_idx * REC_OGND_BLOCK_BYTES;
    if (off_in_raw + want_b > r->raw_data_bytes) {
        want_b = (r->raw_data_bytes > off_in_raw) ? (r->raw_data_bytes - off_in_raw) : 0U;
    }
    if (want_b >= 4U) {
        size_t got_b = fread(blk, 1, want_b, r->fp);
        if (got_b >= 4U) {
            r->blk_pcm_len = decode_ognd_block(blk, got_b, r->blk_pcm);
            r->next_block_idx = blk_idx + 1U;
            if (in_blk_sample < r->blk_pcm_len) {
                r->blk_pcm_pos = in_blk_sample;
                r->samples_read += in_blk_sample;
            }
        }
    }
    return ESP_OK;
}

void recorder_storage_close_wav_stream(rec_wav_reader_t *r)
{
    if (!r) return;
    if (r->fp) {
        fclose(r->fp);
    }
    free(r);

    lock_stor();
    if (s_io_refcount > 0U) {
        s_io_refcount--;
    }
    unlock_stor();
}

static void make_txt_path_locked(const char *rec_name, char *out_path, size_t out_cap)
{
    const char *dot = strrchr(rec_name, '.');
    size_t stem = dot ? (size_t)(dot - rec_name) : strlen(rec_name);
    if (stem > 40U) stem = 40U;
    snprintf(out_path, out_cap, "%s/%.*s.txt", base_dir_for_tier(s_tier), (int)stem, rec_name);
}

esp_err_t recorder_storage_append_transcript(const char *rec_name, uint32_t sec, const char *text)
{
    if (!rec_name || !rec_name[0] || !text || !text[0] || !recorder_storage_is_safe_filename(rec_name)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock_stor();
    if (s_tier == REC_STORAGE_NONE) {
        unlock_stor();
        return ESP_ERR_INVALID_STATE;
    }
    char txt_path[128];
    make_txt_path_locked(rec_name, txt_path, sizeof(txt_path));
    FILE *fp = fopen(txt_path, "ab");
    if (!fp) {
        unlock_stor();
        return ESP_FAIL;
    }
    fprintf(fp, "[%02lu:%02lu] %s\n", (unsigned long)(sec / 60U), (unsigned long)(sec % 60U), text);
    fclose(fp);
    for (size_t i = 0U; i < s_file_count; ++i) {
        if (strcmp(s_files[i].name, rec_name) == 0) {
            s_files[i].has_transcript = true;
            break;
        }
    }
    unlock_stor();
    return ESP_OK;
}

char *recorder_storage_read_transcript_alloc(const char *rec_name)
{
    if (!rec_name || !rec_name[0] || !recorder_storage_is_safe_filename(rec_name)) return NULL;
    lock_stor();
    if (s_tier == REC_STORAGE_NONE) {
        unlock_stor();
        return NULL;
    }
    char txt_path[128];
    make_txt_path_locked(rec_name, txt_path, sizeof(txt_path));
    struct stat st;
    if (stat(txt_path, &st) != 0 || st.st_size <= 0) {
        unlock_stor();
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    if (sz > 65536U) sz = 65536U;
    char *buf = (char *)calloc(1, sz + 1U);
    if (buf) {
        FILE *fp = fopen(txt_path, "rb");
        if (fp) {
            size_t n = fread(buf, 1, sz, fp);
            buf[n] = '\0';
            fclose(fp);
        } else {
            free(buf);
            buf = NULL;
        }
    }
    unlock_stor();
    return buf;
}

bool recorder_storage_resolve_raw_path(const char *name, char *out_path, size_t out_cap, uint32_t *out_size)
{
    if (!name || !out_path || out_cap < 32U || !recorder_storage_is_safe_filename(name)) return false;
    lock_stor();
    if (s_tier == REC_STORAGE_NONE || (s_rec_active && strcmp(s_rec_name, name) == 0)) {
        unlock_stor();
        return false;
    }
    snprintf(out_path, out_cap, "%s/%s", base_dir_for_tier(s_tier), name);
    struct stat st;
    bool ok = (stat(out_path, &st) == 0 && S_ISREG(st.st_mode));
    if (ok && out_size) *out_size = (uint32_t)st.st_size;
    unlock_stor();
    return ok;
}
