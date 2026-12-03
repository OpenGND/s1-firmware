/**
 * @file recorder_audio.h
 * @brief PocketNote Low-Power Full-Duplex Audio Engine (ES8311 DAC + ES7210 ADC + I2S1)
 *
 * Enforces `IO45 = 0` speaker PA hardware mute throughout recording, computes
 * a real-time 48-bar acoustic VU waveform, and supports local playback of both
 * `.wav` and `.ognd` files with O(1) rotary-knob seeking and bookmark jumping.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RECORDER_AUDIO_H
#define RECORDER_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "recorder_storage.h"

#ifdef __cplusplus
extern "C" {
#endif

#define REC_VU_BAR_COUNT    48U

typedef struct {
    bool     dac_ready;
    bool     mic_ready;
    bool     recording;
    bool     playing;
    bool     play_paused;
    char     play_file[48];
    uint32_t play_pos_sec;
    uint32_t play_total_sec;
    uint8_t  rec_level_pct;
    uint8_t  volume;
    uint8_t  vu_bars[REC_VU_BAR_COUNT];
} rec_audio_status_t;

/**
 * @brief Initialize I2S_NUM_1 (16kHz 16-bit stereo), ES8311 DAC (0x18), ES7210 ADC (0x40),
 *        mute IO45 PA, and launch the audio worker task.
 *        Must be called after `opengnd_lcd_hil_init()` and `recorder_storage_init()`.
 */
esp_err_t recorder_audio_init(void);

/** @brief Start recording to active storage tier (strictly forces IO45 = 0). */
esp_err_t recorder_audio_start_record(char *out_filename, size_t out_cap);

/** @brief Stop recording and finalize WAV/OGND headers safely. */
esp_err_t recorder_audio_stop_record(char *out_saved_name, size_t out_cap, uint32_t *out_duration_sec);

/** @brief Start local speaker playback of a `.wav` or `.ognd` file. */
esp_err_t recorder_audio_start_playback(const char *filename);

/** @brief Toggle pause/resume during active playback. */
void recorder_audio_toggle_pause(void);

/** @brief Stop speaker playback immediately and mute IO45 PA. */
void recorder_audio_stop_playback(void);

/** @brief Seek playback position by `delta_sec` (e.g., +5s / -5s from rotary knob). */
void recorder_audio_seek_delta(int delta_sec);

/** @brief Jump directly to a specific second offset during playback. */
void recorder_audio_seek_abs(uint32_t target_sec);

/**
 * @brief Jump to the next Bookmark timestamp on the currently playing file
 *        (wraps to the first bookmark if past the last one).
 * @return Target second jumped to, or -1 if file has no bookmarks.
 */
int32_t recorder_audio_jump_next_bookmark(void);

/** @brief Set speaker playback volume (`0..100`). */
void recorder_audio_set_volume(uint8_t volume);

/** @brief Copy thread-safe snapshot of audio state & 48-bar VU history. */
void recorder_audio_get_status(rec_audio_status_t *out_status);

/** @brief Reset 48-bar VU waveform buffer to quiet baseline. */
void recorder_audio_clear_vu(void);

#ifdef __cplusplus
}
#endif

#endif /* RECORDER_AUDIO_H */
