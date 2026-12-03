/**
 * @file recorder_asr.h
 * @brief ESP32-S3 Standalone Dynamic ASR Engine (LAN Local Whisper/SenseVoice + Cloud BYOK Fallback)
 *
 * Captures 4.5s VAD-gated 16kHz PCM16 slices in PSRAM and posts standard
 * OpenAI-compatible `POST /v1/audio/transcriptions` multipart requests directly
 * from ESP32-S3 (preferring LAN HTTP local ASR, falling back to Cloud HTTPS BYOK,
 * and degrading cleanly to pure offline TF recording when disconnected).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RECORDER_ASR_H
#define RECORDER_ASR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define REC_ASR_MAX_LINES       4U
#define REC_ASR_LINE_BYTES      96U

typedef enum {
    REC_ASR_STATE_OFF = 0,
    REC_ASR_STATE_IDLE = 1,
    REC_ASR_STATE_LISTENING = 2,
    REC_ASR_STATE_SENDING_LAN = 3,
    REC_ASR_STATE_SENDING_CLOUD = 4,
    REC_ASR_STATE_ACTIVE_LAN = 5,
    REC_ASR_STATE_ACTIVE_CLOUD = 6,
    REC_ASR_STATE_OFFLINE = 7,
    REC_ASR_STATE_ERROR = 8,
} rec_asr_state_t;

typedef struct {
    bool            enabled;
    bool            configured;
    bool            has_local;
    bool            has_cloud;
    rec_asr_state_t state;
    uint32_t        chunks_ok;
    uint32_t        chunks_err;
    char            status_note[48];
    char            lines[REC_ASR_MAX_LINES][REC_ASR_LINE_BYTES];
    uint8_t         line_count;
} rec_asr_live_t;

/** @brief Load NVS ASR config, allocate PSRAM slice buffers, and start background worker task. */
esp_err_t recorder_asr_init(void);

/** @brief Return true if ASR is enabled and at least one endpoint (local or cloud) is configured. */
bool recorder_asr_should_keep_wifi(void);

/** @brief Notify ASR engine that a new recording started (clears live subtitle buffer). */
void recorder_asr_on_record_start(const char *rec_filename);

/** @brief Notify ASR engine that recording stopped (flushes final voiced slice if >= 1s). */
void recorder_asr_on_record_stop(void);

/** @brief Push captured 16kHz Mono PCM16 samples from audio capture task (non-blocking). */
void recorder_asr_push_pcm(const int16_t *samples, size_t count);

/** @brief Inform ASR engine whether Wi-Fi STA is connected and battery allows live ASR. */
void recorder_asr_set_runtime_allow(bool wifi_sta_ready, bool battery_ok);

/** @brief Copy thread-safe snapshot of live ASR status and recent subtitle lines. */
void recorder_asr_get_live(rec_asr_live_t *out_live);

/** @brief Build JSON object of current ASR configuration (API key masked). */
cJSON *recorder_asr_get_config_json(void);

/** @brief Apply partial/full JSON config patch and persist to NVS. */
esp_err_t recorder_asr_apply_config_json(const cJSON *json);

/** @brief Toggle live ASR enabled flag and persist to NVS. */
bool recorder_asr_toggle_enabled(void);

#ifdef __cplusplus
}
#endif

#endif /* RECORDER_ASR_H */
