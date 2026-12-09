/**
 * @file convoai_audio.h
 * @brief OpenGND SKU-01 Full-Duplex Audio Engine (ES8311 + ES7210 + I2S1 + AEC/Ducking + Chimes)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CONVOAI_AUDIO_H
#define CONVOAI_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CONVOAI_AUDIO_SAMPLE_RATE_HZ    16000U
#define CONVOAI_AUDIO_FRAME_SAMPLES     320U    /* 20ms @ 16kHz mono */

typedef enum {
    CONVOAI_CHIME_NONE = 0,
    CONVOAI_CHIME_CONNECT,
    CONVOAI_CHIME_HANGUP,
    CONVOAI_CHIME_INTERCOM,
    CONVOAI_CHIME_TEST,
    CONVOAI_CHIME_ERROR,
} convoai_chime_t;

typedef void (*convoai_audio_uplink_cb_t)(const int16_t *pcm16, size_t samples, void *user_ctx);

esp_err_t convoai_audio_init(void);
bool convoai_audio_is_dac_ready(void);
bool convoai_audio_is_mic_ready(void);

void convoai_audio_set_output_config(uint8_t volume, bool spk_muted);
void convoai_audio_set_mic_muted(bool mic_muted);
bool convoai_audio_is_mic_muted(void);

esp_err_t convoai_audio_set_live_streaming(bool active,
                                           convoai_audio_uplink_cb_t uplink_cb,
                                           void *user_ctx);

/** Push decoded 16kHz mono PCM16 into speaker playback ring buffer */
void convoai_audio_push_downlink_pcm16(const int16_t *pcm, size_t samples);

/** Decode 4-bit IMA-ADPCM ("OGND" or 4-byte header) and push into speaker ring buffer */
void convoai_audio_push_downlink_adpcm(const uint8_t *adpcm, size_t len);

void convoai_audio_set_local_uplink(convoai_audio_uplink_cb_t callback);
/** Take ownership only when successfully queued. Decode batches directly in the TX task. */
esp_err_t convoai_audio_queue_usb_adpcm(uint8_t *data, size_t len);
bool convoai_audio_usb_playing(void);
void convoai_audio_cancel_usb(void);

/** Clear queued downlink playback audio */
void convoai_audio_clear_downlink(void);

/** Return PCM samples buffered but not yet submitted to I2S. */
size_t convoai_audio_pending_downlink_samples(void);

/** Trigger non-blocking harmonic chime (connect / hangup / intercom / test) */
void convoai_audio_play_chime(convoai_chime_t chime);

/** Read current real-time uplink mic & downlink speaker VU levels (0..100%) */
void convoai_audio_get_vu(uint8_t *out_mic_pct, uint8_t *out_spk_pct);

/** Approximate RMS energy of the latest mic frame (used for Edge WS fallback VAD) */
uint32_t convoai_audio_get_last_mic_abs_avg(void);

#ifdef __cplusplus
}
#endif

#endif /* CONVOAI_AUDIO_H */
