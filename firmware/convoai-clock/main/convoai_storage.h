/**
 * @file convoai_storage.h
 * @brief OpenGND SKU-01 Unified 256MB TF Card (/sdcard/opengnd), Long-Duration Recorder,
 *        Persistent Alarms/Timers & Hardware Tool Executor.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CONVOAI_STORAGE_H
#define CONVOAI_STORAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CONVOAI_MAX_ALARMS           8U
#define CONVOAI_REC_QUOTA_KB         (90U * 1024U) /* 90 MB recording quota on 256MB TF card */

typedef struct {
    bool     sdcard_mounted;
    uint32_t sdcard_total_mb;
    uint32_t sdcard_free_mb;
    uint32_t rec_used_kb;
    uint32_t rec_count;
    bool     rec_active;
    uint32_t rec_elapsed_s;
    char     rec_active_name[48];
    uint8_t  alarm_count;
    bool     timer_active;
    uint32_t timer_remaining_s;
    char     timer_label[48];
    bool     ringing;
    char     ringing_label[48];
} convoai_storage_status_t;

/** Mount 1-bit SDMMC TF card (/sdcard), create /sdcard/opengnd/{config,audio,recordings}, load alarms. */
void convoai_storage_init(void);

/** Snapshot current TF card, recorder, alarm & timer status. */
void convoai_storage_get_status(convoai_storage_status_t *out);

/** Append TF card, recorder, alarm & timer fields to a cJSON status object. */
void convoai_storage_add_status_json(cJSON *obj);

/** Start recording 16kHz mono mic audio (4-bit IMA-ADPCM @ 8KB/s) to /sdcard/opengnd/recordings/. */
esp_err_t convoai_rec_start(char *out_name, size_t out_len);

/** Stop active recording and finalize header + fsync. */
esp_err_t convoai_rec_stop(void);

/** Feed 16kHz mono PCM16 frames from ES7210 mic task (non-blocking, PSRAM ring buffer). */
void convoai_rec_feed_pcm16(const int16_t *pcm16, size_t samples, void *user_ctx);

bool convoai_rec_is_active(void);

/** Build JSON array of recordings in /sdcard/opengnd/recordings/. Caller owns returned cJSON. */
cJSON *convoai_rec_list_json(void);

/** Delete a recording by sanitized filename (e.g. REC_0001.ognd). */
esp_err_t convoai_rec_delete(const char *name);

/** Build full sanitized path for a recording; returns false if name is invalid or missing. */
bool convoai_rec_resolve_path(const char *name, char *out_path, size_t out_len);

/** Build standard 16kHz PCM16 WAV header (44 bytes) for an .ognd recording; returns payload PCM byte size. */
bool convoai_rec_inspect_wav_stream(const char *path, uint32_t *out_total_samples, uint32_t *out_total_blocks);

/** Decode one 256-byte IMA-ADPCM block (505 samples) from an .ognd recording file. */
size_t convoai_rec_decode_ognd_block(const uint8_t *blk256, int16_t *out_pcm505);

/* --- Persistent Alarms & Countdown Timer --- */

/** Tick alarms & countdown timer once per second; returns true if ringing state or countdown changed. */
bool convoai_alarm_tick_1s(void);

/** Dismiss active ringing alarm/timer. Returns true if it was ringing. */
bool convoai_alarm_dismiss(void);

/** Build JSON object `{alarms: [...], timer: {...}, ringing: bool}`. Caller owns returned cJSON. */
cJSON *convoai_alarm_state_json(void);

/** Add or update an alarm (hour 0..23, minute 0..59, repeat: "once"|"daily"|"weekdays"). */
esp_err_t convoai_alarm_add(uint8_t hour, uint8_t minute, const char *repeat, const char *label, uint32_t *out_id);

/** Delete alarm by ID (or id==0 to clear all). */
esp_err_t convoai_alarm_delete(uint32_t id);

/** Start countdown / Pomodoro timer in seconds. */
esp_err_t convoai_timer_start(uint32_t duration_s, const char *label);

/** Cancel active countdown timer. */
void convoai_timer_cancel(void);

#ifdef __cplusplus
}
#endif

#endif /* CONVOAI_STORAGE_H */
