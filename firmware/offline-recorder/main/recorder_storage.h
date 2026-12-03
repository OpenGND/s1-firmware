/**
 * @file recorder_storage.h
 * @brief PocketNote Dual-Tier Reliable Storage (1-bit SDMMC + SPIFFS 1MB Fallback)
 *        with PSRAM Ring Buffer, 5s Periodic WAV/OGND Sync & .bm Bookmarks
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RECORDER_STORAGE_H
#define RECORDER_STORAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define REC_SAMPLE_RATE_HZ          16000U
#define REC_MAX_FILES               64U
#define REC_MAX_BOOKMARKS           64U
#define REC_WAV_HEADER_BYTES        44U
#define REC_OGND_HEADER_BYTES       32U
#define REC_OGND_BLOCK_BYTES        256U
#define REC_OGND_BLOCK_SAMPLES      505U

typedef enum {
    REC_STORAGE_NONE = 0,
    REC_STORAGE_SDCARD = 1,
    REC_STORAGE_FLASH = 2,
} rec_storage_tier_t;

typedef enum {
    REC_FMT_WAV = 0,
    REC_FMT_OGND = 1,
} rec_file_format_t;

typedef struct {
    char              name[48];
    uint32_t          size_bytes;
    uint32_t          duration_sec;
    uint32_t          total_samples;
    rec_file_format_t format;
    bool              has_transcript;
    uint8_t           bookmark_count;
    uint32_t          bookmarks_sec[REC_MAX_BOOKMARKS];
} rec_file_info_t;

typedef struct {
    rec_storage_tier_t tier;
    uint32_t           free_kb;
    uint32_t           total_kb;
    bool               recording;
    bool               storage_full_stop;
    char               active_file[48];
    uint32_t           active_sec;
    uint8_t            active_bookmarks_count;
    uint32_t           active_bookmarks_sec[REC_MAX_BOOKMARKS];
    uint32_t           file_count;
} rec_storage_status_t;

typedef struct rec_wav_reader_s rec_wav_reader_t;

/**
 * @brief Initialize PSRAM ring buffer, writer task, and mount initial storage
 *        (1-bit SDMMC `/sdcard` or SPIFFS `"emote_gen"` `/flashrec`).
 */
esp_err_t recorder_storage_init(void);

/**
 * @brief Idle hotplug check: detect TF card insertion/removal when not recording
 *        or streaming files, and transparently switch between `/sdcard` and `/flashrec`.
 */
void recorder_storage_probe_hotplug(void);

/** @brief Force immediate rescan of files and free space on active storage tier. */
void recorder_storage_rescan(void);

/** @brief Thread-safe snapshot of storage status & active recording telemetry. */
void recorder_storage_get_status(rec_storage_status_t *out_status);

/** @brief Return storage tier string (`"sdcard"`, `"flash"`, or `"none"`). */
const char *recorder_storage_tier_str(rec_storage_tier_t tier);

/** @brief Copy cached file list (newest first) up to `max_files`. */
size_t recorder_storage_copy_file_list(rec_file_info_t *out_files, size_t max_files);

/** @brief Lookup metadata for a single file by basename. */
bool recorder_storage_find_file(const char *name, rec_file_info_t *out_info);

/**
 * @brief Open a new recording file (`REC_XXXX.wav` on SD or `REC_XXXX.ognd` on Flash)
 *        and start background 5s-checkpointed writer task.
 */
esp_err_t recorder_storage_start_recording(char *out_name, size_t out_name_cap);

/**
 * @brief Enqueue captured 16kHz Mono PCM16 samples into the 256KB PSRAM ring buffer.
 *        Called from the audio capture task.
 */
void recorder_storage_push_pcm(const int16_t *samples, size_t count);

/**
 * @brief Record a second-granularity重点 bookmark into RAM and `.bm` JSON sidecar.
 */
esp_err_t recorder_storage_add_bookmark(uint32_t *out_sec, uint8_t *out_count);

/**
 * @brief Drain PSRAM ring buffer, flush & update final WAV/OGND header with exact
 *        RIFF/data sizes, `fsync()` + close file, and refresh file index.
 */
esp_err_t recorder_storage_stop_recording(char *out_saved_name,
                                          size_t out_cap,
                                          uint32_t *out_duration_sec);

/** @brief Return true once if writer auto-stopped due to full Flash/SD capacity. */
bool recorder_storage_consume_full_stop_flag(void);

/** @brief Validate a filename against path traversal (`..`, `/`, `\`) and delete it + `.bm`. */
esp_err_t recorder_storage_delete_file(const char *name);

/** @brief Validate basename safety for HTTP/API parameters. */
bool recorder_storage_is_safe_filename(const char *name);

/* --- Streaming WAV Reader (Transparently Decodes `.ognd` -> 16kHz PCM16 WAV) --- */

/**
 * @brief Open `.wav` or `.ognd` for streaming standard 16kHz Mono PCM16 WAV data.
 *        Holds an IO refcount until `recorder_storage_close_wav_stream()`.
 */
rec_wav_reader_t *recorder_storage_open_wav_stream(const char *name,
                                                   uint32_t *out_wav_total_bytes,
                                                   uint32_t *out_data_bytes,
                                                   uint32_t *out_duration_sec);

/** @brief Populate canonical 44-byte RIFF/WAVE header for the opened stream. */
void recorder_storage_build_wav_header(const rec_wav_reader_t *r, uint8_t out_hdr44[44]);

/**
 * @brief Read up to `max_bytes` of PCM16 audio bytes (even-aligned).
 * @return >0 bytes read, 0 on EOF, <0 on read error.
 */
int recorder_storage_read_wav_pcm_bytes(rec_wav_reader_t *r, uint8_t *out_pcm, size_t max_bytes);

/** @brief Seek stream position to `target_sec` (O(1) on both `.wav` and `.ognd`). */
esp_err_t recorder_storage_seek_wav_sec(rec_wav_reader_t *r, uint32_t target_sec);

/** @brief Close stream and release IO refcount. */
void recorder_storage_close_wav_stream(rec_wav_reader_t *r);

/** @brief Append a timestamped ASR transcript segment to `<stem>.txt` sidecar. */
esp_err_t recorder_storage_append_transcript(const char *rec_name, uint32_t sec, const char *text);

/** @brief Read full `<stem>.txt` sidecar into a heap-allocated NUL-terminated buffer (caller frees). */
char *recorder_storage_read_transcript_alloc(const char *rec_name);

/** @brief Resolve validated on-disk path and byte size for raw `.ognd`/`.wav` transfer. */
bool recorder_storage_resolve_raw_path(const char *name, char *out_path, size_t out_cap, uint32_t *out_size);

#ifdef __cplusplus
}
#endif

#endif /* RECORDER_STORAGE_H */
