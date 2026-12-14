/**
 * @file convoai_audio.c
 * @brief OpenGND SKU-01 Full-Duplex Audio Engine (ES8311 + ES7210 + I2S1)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "convoai_audio.h"
#include "board_pins.h"
#include "opengnd_lcd_hil.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "convoai_audio";

#define DL_RING_CAP_SAMPLES     (12U * CONVOAI_AUDIO_SAMPLE_RATE_HZ)
#define DL_RING_FALLBACK_SAMPLES 32768U
static size_t s_dl_capacity_samples = DL_RING_CAP_SAMPLES;
#define CHIME_CHUNK_SAMPLES     256U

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

static SemaphoreHandle_t s_ring_lock = NULL;
static i2s_chan_handle_t s_tx_chan = NULL;
static i2s_chan_handle_t s_rx_chan = NULL;
static i2c_master_dev_handle_t s_es8311_dev = NULL;
static i2c_master_dev_handle_t s_es7210_dev = NULL;
static SemaphoreHandle_t s_codec_i2c_lock = NULL;

static bool s_dac_ready = false;
static bool s_mic_ready = false;

static volatile uint8_t s_volume = 78U;
static volatile bool s_spk_muted = false;
static volatile bool s_mic_muted = false;
static volatile bool s_live_streaming = false;
static volatile convoai_chime_t s_pending_chime = CONVOAI_CHIME_NONE;

static convoai_audio_uplink_cb_t s_uplink_cb = NULL;
static void *s_uplink_ctx = NULL;
static _Atomic(convoai_audio_uplink_cb_t) s_local_uplink;
static uint8_t *s_usb_adpcm;
static size_t s_usb_adpcm_len;
static bool s_usb_audio_busy;
static atomic_bool s_usb_audio_cancel;

/* Downlink PCM16 ring buffer in PSRAM */
static int16_t *s_dl_ring = NULL;
static size_t s_dl_head = 0U;
static size_t s_dl_tail = 0U;
static size_t s_dl_count = 0U;

/* Real-time VU & software echo suppression envelope */
static volatile uint32_t s_dl_env = 0U;
static volatile uint32_t s_mic_abs_avg = 0U;
static volatile uint8_t s_mic_vu_pct = 0U;
static volatile uint8_t s_spk_vu_pct = 0U;
static volatile bool s_pa_enabled = false;

static void set_pa_enabled(bool en)
{
    s_pa_enabled = en;
    if (BOARD_PA_ENABLE_PIN != BOARD_PIN_NC) {
        int lvl = en ? BOARD_PA_ENABLE_ACTIVE_LEVEL : !BOARD_PA_ENABLE_ACTIVE_LEVEL;
        gpio_set_level((gpio_num_t)BOARD_PA_ENABLE_PIN, lvl);
    }
}

static esp_err_t codec_write_reg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    if (!dev) return ESP_ERR_INVALID_STATE;
    const uint8_t tx[2] = {reg, val};
    return i2c_master_transmit(dev, tx, sizeof(tx), 50);
}

static void apply_es8311_hw_volume(uint8_t volume, bool muted)
{
    if (!s_dac_ready || !s_es8311_dev) {
        if (muted || volume == 0U) {
            set_pa_enabled(false);
        }
        return;
    }
    uint8_t eff_vol = (volume > 100U) ? 100U : volume;
    if (s_codec_i2c_lock) {
        (void)xSemaphoreTake(s_codec_i2c_lock, pdMS_TO_TICKS(50));
    }
    if (muted || eff_vol == 0U) {
        codec_write_reg(s_es8311_dev, 0x32, 0x00);
        codec_write_reg(s_es8311_dev, 0x31, 0x60);
        if (s_codec_i2c_lock) {
            xSemaphoreGive(s_codec_i2c_lock);
        }
        set_pa_enabled(false);
    } else {
        float db = -45.5f + ((float)eff_vol * 50.0f) / 100.0f;
        int reg = (int)lroundf((db + 95.5f) * 2.0f);
        if (reg < 0x01) reg = 0x01;
        if (reg > 0xCA) reg = 0xCA;
        codec_write_reg(s_es8311_dev, 0x31, 0x00);
        codec_write_reg(s_es8311_dev, 0x32, (uint8_t)reg);
        if (s_codec_i2c_lock) {
            xSemaphoreGive(s_codec_i2c_lock);
        }
    }
}

static void init_es8311(i2c_master_bus_handle_t bus)
{
    if (!bus || i2c_master_probe(bus, BOARD_AUDIO_DAC_I2C_ADDR, 50) != ESP_OK) {
        ESP_LOGW(TAG, "ES8311 DAC (0x%02X) not found", BOARD_AUDIO_DAC_I2C_ADDR);
        return;
    }
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_AUDIO_DAC_I2C_ADDR,
        .scl_speed_hz = BOARD_I2C_FREQ_HZ,
    };
    if (i2c_master_bus_add_device(bus, &cfg, &s_es8311_dev) != ESP_OK) {
        return;
    }

    codec_write_reg(s_es8311_dev, 0x00, 0x1F);
    vTaskDelay(pdMS_TO_TICKS(10));
    codec_write_reg(s_es8311_dev, 0x00, 0x80);
    codec_write_reg(s_es8311_dev, 0x01, 0x3F);
    codec_write_reg(s_es8311_dev, 0x02, 0x00);
    codec_write_reg(s_es8311_dev, 0x03, 0x10);
    codec_write_reg(s_es8311_dev, 0x04, 0x20);
    codec_write_reg(s_es8311_dev, 0x05, 0x00);
    codec_write_reg(s_es8311_dev, 0x06, 0x03);
    codec_write_reg(s_es8311_dev, 0x07, 0x00);
    codec_write_reg(s_es8311_dev, 0x08, 0xFF);
    codec_write_reg(s_es8311_dev, 0x09, 0x0C);
    codec_write_reg(s_es8311_dev, 0x0A, 0x0C);
    codec_write_reg(s_es8311_dev, 0x0D, 0x01);
    codec_write_reg(s_es8311_dev, 0x0E, 0x02);
    codec_write_reg(s_es8311_dev, 0x12, 0x00);
    codec_write_reg(s_es8311_dev, 0x13, 0x10);
    codec_write_reg(s_es8311_dev, 0x14, 0x1A);
    codec_write_reg(s_es8311_dev, 0x17, 0xBF);
    codec_write_reg(s_es8311_dev, 0x37, 0x08);

    s_dac_ready = true;
    apply_es8311_hw_volume(s_volume, s_spk_muted);
    ESP_LOGI(TAG, "ES8311 DAC ready at 0x%02X", BOARD_AUDIO_DAC_I2C_ADDR);
}

static void init_es7210(i2c_master_bus_handle_t bus)
{
    if (!bus || i2c_master_probe(bus, BOARD_AUDIO_ADC_I2C_ADDR, 50) != ESP_OK) {
        ESP_LOGW(TAG, "ES7210 ADC (0x%02X) not found", BOARD_AUDIO_ADC_I2C_ADDR);
        return;
    }
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_AUDIO_ADC_I2C_ADDR,
        .scl_speed_hz = BOARD_I2C_FREQ_HZ,
    };
    if (i2c_master_bus_add_device(bus, &cfg, &s_es7210_dev) != ESP_OK) {
        return;
    }

    codec_write_reg(s_es7210_dev, 0x00, 0xFF);
    vTaskDelay(pdMS_TO_TICKS(10));
    codec_write_reg(s_es7210_dev, 0x00, 0x41);
    codec_write_reg(s_es7210_dev, 0x01, 0x3F);
    codec_write_reg(s_es7210_dev, 0x09, 0x30);
    codec_write_reg(s_es7210_dev, 0x0A, 0x30);
    codec_write_reg(s_es7210_dev, 0x23, 0x2A);
    codec_write_reg(s_es7210_dev, 0x22, 0x0A);
    codec_write_reg(s_es7210_dev, 0x21, 0x2A);
    codec_write_reg(s_es7210_dev, 0x20, 0x0A);
    codec_write_reg(s_es7210_dev, 0x08, 0x10);
    codec_write_reg(s_es7210_dev, 0x11, 0x60);
    codec_write_reg(s_es7210_dev, 0x12, 0x00);
    codec_write_reg(s_es7210_dev, 0x40, 0x43);
    codec_write_reg(s_es7210_dev, 0x41, 0x70);
    codec_write_reg(s_es7210_dev, 0x42, 0x70);
    codec_write_reg(s_es7210_dev, 0x43, 0x1A);
    codec_write_reg(s_es7210_dev, 0x44, 0x1A);
    codec_write_reg(s_es7210_dev, 0x45, 0x00);
    codec_write_reg(s_es7210_dev, 0x46, 0x00);
    codec_write_reg(s_es7210_dev, 0x47, 0x08);
    codec_write_reg(s_es7210_dev, 0x48, 0x08);
    codec_write_reg(s_es7210_dev, 0x49, 0x08);
    codec_write_reg(s_es7210_dev, 0x4A, 0x08);
    codec_write_reg(s_es7210_dev, 0x07, 0x20);
    codec_write_reg(s_es7210_dev, 0x02, 0xC1);
    codec_write_reg(s_es7210_dev, 0x06, 0x00);
    codec_write_reg(s_es7210_dev, 0x4B, 0x00);
    codec_write_reg(s_es7210_dev, 0x4C, 0xFF);
    codec_write_reg(s_es7210_dev, 0x14, 0x03);
    codec_write_reg(s_es7210_dev, 0x15, 0x00);
    codec_write_reg(s_es7210_dev, 0x01, 0x00);
    codec_write_reg(s_es7210_dev, 0x00, 0x71);
    codec_write_reg(s_es7210_dev, 0x00, 0x41);

    s_mic_ready = true;
    ESP_LOGI(TAG, "ES7210 Dual-Mic ADC ready at 0x%02X", BOARD_AUDIO_ADC_I2C_ADDR);
}

static int16_t ima_decode_nibble(uint8_t nibble, int32_t *predictor, int32_t *step_index)
{
    int32_t step = s_ima_step_table[*step_index];
    int32_t diff = step >> 3;
    if (nibble & 4U) diff += step;
    if (nibble & 2U) diff += step >> 1;
    if (nibble & 1U) diff += step >> 2;
    int32_t pred = *predictor;
    pred = (nibble & 8U) ? (pred - diff) : (pred + diff);
    if (pred > 32767) pred = 32767;
    if (pred < -32768) pred = -32768;
    *predictor = pred;

    int32_t idx = *step_index + s_ima_index_table[nibble & 0x0FU];
    if (idx < 0) idx = 0;
    if (idx > 88) idx = 88;
    *step_index = idx;
    return (int16_t)pred;
}

typedef struct {
    int32_t predictor;
    int32_t step_index;
    size_t offset;
} adpcm_decoder_t;

static bool adpcm_init(adpcm_decoder_t *decoder, const uint8_t *data, size_t size)
{
    if (!data || size < 5U) return false;
    const bool ognd = memcmp(data, "OGND", 4U) == 0;
    if (ognd && size < 17U) return false;
    const size_t initial = ognd ? 12U : 0U;
    decoder->predictor = (int16_t)((uint16_t)data[initial] | ((uint16_t)data[initial + 1U] << 8U));
    decoder->step_index = data[initial + 2U] > 88U ? 88 : data[initial + 2U];
    decoder->offset = initial + 4U;
    return true;
}

static size_t adpcm_decode_frame(adpcm_decoder_t *decoder, const uint8_t *data, size_t size,
                                 int16_t out[CONVOAI_AUDIO_FRAME_SAMPLES])
{
    size_t count = 0U;
    while (decoder->offset < size && count + 2U <= CONVOAI_AUDIO_FRAME_SAMPLES) {
        uint8_t byte = data[decoder->offset++];
        out[count++] = ima_decode_nibble(byte & 15U, &decoder->predictor, &decoder->step_index);
        out[count++] = ima_decode_nibble(byte >> 4U, &decoder->predictor, &decoder->step_index);
    }
    return count;
}

static size_t ring_pop(int16_t *dst, size_t max_samples)
{
    if (!s_dl_ring || !dst || max_samples == 0U || !s_ring_lock) {
        return 0U;
    }
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    size_t n = (s_dl_count < max_samples) ? s_dl_count : max_samples;
    for (size_t i = 0; i < n; ++i) {
        dst[i] = s_dl_ring[s_dl_tail];
        s_dl_tail = (s_dl_tail + 1U) % s_dl_capacity_samples;
    }
    s_dl_count -= n;
    xSemaphoreGive(s_ring_lock);
    return n;
}

size_t convoai_audio_pending_downlink_samples(void)
{
    if (!s_ring_lock) return 0U;
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    size_t n = s_dl_count;
    xSemaphoreGive(s_ring_lock);
    return n;
}

static void pa_open_clean(int16_t *stereo_scratch)
{
    if (s_pa_enabled) {
        return;
    }
    if (s_tx_chan && stereo_scratch) {
        memset(stereo_scratch, 0, CHIME_CHUNK_SAMPLES * 2U * sizeof(int16_t));
        size_t bw = 0U;
        (void)i2s_channel_write(s_tx_chan, stereo_scratch, CHIME_CHUNK_SAMPLES * 2U * sizeof(int16_t), &bw, pdMS_TO_TICKS(60));
    }
    set_pa_enabled(true);
    vTaskDelay(pdMS_TO_TICKS(28));
}

static void pa_drain_and_close(int16_t *stereo_scratch)
{
    if (s_tx_chan && stereo_scratch) {
        memset(stereo_scratch, 0, CHIME_CHUNK_SAMPLES * 2U * sizeof(int16_t));
        for (size_t k = 0; k < 16U; ++k) {
            size_t bw = 0U;
            (void)i2s_channel_write(s_tx_chan, stereo_scratch, CHIME_CHUNK_SAMPLES * 2U * sizeof(int16_t), &bw, pdMS_TO_TICKS(80));
        }
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    set_pa_enabled(false);
}

static void write_mono_stereo_frame(const int16_t *mono, size_t count, int16_t *stereo_scratch, bool track_env)
{
    if (!s_tx_chan || !s_dac_ready || count == 0U) {
        return;
    }
    if (s_spk_muted || s_volume == 0U) {
        memset(stereo_scratch, 0, count * 2U * sizeof(int16_t));
        size_t bw = 0U;
        (void)i2s_channel_write(s_tx_chan, stereo_scratch, count * 2U * sizeof(int16_t), &bw, pdMS_TO_TICKS(60));
        if (track_env) {
            s_dl_env = (s_dl_env * 3U) / 4U;
            s_spk_vu_pct = 0U;
        }
        return;
    }

    int32_t vol = (s_volume > 100U) ? 100 : (int32_t)s_volume;
    int32_t gain_q8 = (vol * vol * 230) / 10000;
    uint64_t sum_abs = 0ULL;
    for (size_t i = 0; i < count; ++i) {
        int32_t v = s_dac_ready
                        ? (int32_t)mono[i]
                        : (((int32_t)mono[i] * gain_q8) >> 8);
        if (v > 27500) {
            float ex = (float)(v - 27500);
            v = 27500 + (int32_t)((4000.0f * ex) / (ex + 4000.0f));
        } else if (v < -27500) {
            float ex = (float)(-27500 - v);
            v = -27500 - (int32_t)((4000.0f * ex) / (ex + 4000.0f));
        }
        if (v > 31500) v = 31500;
        if (v < -31500) v = -31500;
        stereo_scratch[2U * i] = (int16_t)v;
        stereo_scratch[2U * i + 1U] = (int16_t)v;
        sum_abs += (uint64_t)((v < 0) ? -v : v);
    }

    if (track_env) {
        uint32_t avg = (uint32_t)(sum_abs / count);
        uint32_t prev = s_dl_env;
        s_dl_env = (avg > prev) ? avg : ((prev * 7U + avg) / 8U);
        uint32_t vu = (avg * 100U) / 5000U;
        if (vu > 100U) vu = 100U;
        s_spk_vu_pct = (uint8_t)vu;
    }

    size_t bw = 0U;
    (void)i2s_channel_write(s_tx_chan, stereo_scratch, count * 2U * sizeof(int16_t), &bw, pdMS_TO_TICKS(60));
}

static void play_harmonic_chime(convoai_chime_t chime, int16_t *stereo_scratch)
{
    if (!s_tx_chan || !s_dac_ready || s_spk_muted || chime == CONVOAI_CHIME_NONE) {
        return;
    }

    typedef struct { float freq; uint16_t start_ms; uint16_t dur_ms; float amp; } tone_note_t;
    tone_note_t notes[4] = {0};
    size_t cnt = 0U;

    switch (chime) {
        case CONVOAI_CHIME_CONNECT:
            notes[0] = (tone_note_t){523.25f, 0,   140, 0.65f};
            notes[1] = (tone_note_t){783.99f, 95,  220, 0.72f};
            cnt = 2U;
            break;
        case CONVOAI_CHIME_HANGUP:
            /* Crisp harmonic descending end chime */
            notes[0] = (tone_note_t){783.99f, 0,   140, 0.72f};
            notes[1] = (tone_note_t){587.33f, 80,  160, 0.68f};
            notes[2] = (tone_note_t){392.00f, 165, 280, 0.75f};
            cnt = 3U;
            break;
        case CONVOAI_CHIME_INTERCOM:
            notes[0] = (tone_note_t){659.25f, 0,   110, 0.68f};
            notes[1] = (tone_note_t){880.00f, 90,  220, 0.75f};
            cnt = 2U;
            break;
        case CONVOAI_CHIME_ERROR:
            notes[0] = (tone_note_t){440.00f, 0,   110, 0.70f};
            notes[1] = (tone_note_t){329.63f, 120, 180, 0.70f};
            cnt = 2U;
            break;
        case CONVOAI_CHIME_TEST:
        default:
            notes[0] = (tone_note_t){523.25f, 0,   420, 0.68f};
            notes[1] = (tone_note_t){659.25f, 75,  420, 0.65f};
            notes[2] = (tone_note_t){783.99f, 150, 440, 0.65f};
            notes[3] = (tone_note_t){1174.66f, 225, 520, 0.58f};
            cnt = 4U;
            break;
    }

    uint32_t total_samples = 0U;
    for (size_t i = 0; i < cnt; ++i) {
        uint32_t end_s = ((uint32_t)(notes[i].start_ms + notes[i].dur_ms) * CONVOAI_AUDIO_SAMPLE_RATE_HZ) / 1000U;
        if (end_s > total_samples) total_samples = end_s;
    }
    if (total_samples == 0U) return;

    int16_t mono[CHIME_CHUNK_SAMPLES];
    pa_open_clean(stereo_scratch);

    uint32_t pos = 0U;
    while (pos < total_samples && !s_spk_muted) {
        size_t chunk = total_samples - pos;
        if (chunk > CHIME_CHUNK_SAMPLES) chunk = CHIME_CHUNK_SAMPLES;
        for (size_t i = 0; i < chunk; ++i) {
            uint32_t s = pos + (uint32_t)i;
            float acc = 0.0f;
            for (size_t n = 0; n < cnt; ++n) {
                uint32_t st_s = ((uint32_t)notes[n].start_ms * CONVOAI_AUDIO_SAMPLE_RATE_HZ) / 1000U;
                uint32_t dur_s = ((uint32_t)notes[n].dur_ms * CONVOAI_AUDIO_SAMPLE_RATE_HZ) / 1000U;
                if (s < st_s || s - st_s >= dur_s) continue;
                float t = (float)(s - st_s) / (float)CONVOAI_AUDIO_SAMPLE_RATE_HZ;
                float env = expf(-4.5f * t);
                if (t < 0.010f) env *= (t / 0.010f);
                float w = 2.0f * 3.14159265f * notes[n].freq;
                acc += (sinf(w * t) + 0.30f * sinf(2.0f * w * t) * expf(-3.0f * t)) * env * notes[n].amp;
            }
            float scaled = acc * 12000.0f;
            if (scaled > 31500.0f) scaled = 31500.0f;
            if (scaled < -31500.0f) scaled = -31500.0f;
            mono[i] = (int16_t)scaled;
        }
        write_mono_stereo_frame(mono, chunk, stereo_scratch, false);
        pos += (uint32_t)chunk;
    }

    if ((!s_live_streaming && convoai_audio_pending_downlink_samples() == 0U) || s_spk_muted) {
        pa_drain_and_close(stereo_scratch);
    }
}

static bool play_usb_adpcm(int16_t *mono, int16_t *stereo)
{
    if (!s_ring_lock) return false;
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    uint8_t *data = s_usb_adpcm;
    size_t size = s_usb_adpcm_len;
    s_usb_adpcm = NULL;
    xSemaphoreGive(s_ring_lock);
    if (!data) return false;

    adpcm_decoder_t decoder;
    if (adpcm_init(&decoder, data, size) && !atomic_load(&s_usb_audio_cancel)) {
        pa_open_clean(stereo);
        while (decoder.offset < size && !atomic_load(&s_usb_audio_cancel) && !s_live_streaming) {
            size_t count = adpcm_decode_frame(&decoder, data, size, mono);
            write_mono_stereo_frame(mono, count, stereo, true);
        }
        pa_drain_and_close(stereo);
    }
    free(data);

    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    s_usb_audio_busy = false;
    xSemaphoreGive(s_ring_lock);
    return true;
}

static void audio_tx_task(void *arg)
{
    (void)arg;
    static int16_t mono_tx[CONVOAI_AUDIO_FRAME_SAMPLES];
    static int16_t stereo_tx[CONVOAI_AUDIO_FRAME_SAMPLES * 2U];

    for (;;) {
        if (play_usb_adpcm(mono_tx, stereo_tx)) continue;

        convoai_chime_t ch = s_pending_chime;
        if (ch != CONVOAI_CHIME_NONE) {
            s_pending_chime = CONVOAI_CHIME_NONE;
            play_harmonic_chime(ch, stereo_tx);
            continue;
        }

        size_t avail = convoai_audio_pending_downlink_samples();
        if (s_live_streaming || avail > 0U) {
            if (!s_spk_muted && s_dac_ready) {
                pa_open_clean(stereo_tx);
            } else {
                set_pa_enabled(false);
            }
            size_t got = ring_pop(mono_tx, CONVOAI_AUDIO_FRAME_SAMPLES);
            if (got < CONVOAI_AUDIO_FRAME_SAMPLES) {
                memset(&mono_tx[got], 0, (CONVOAI_AUDIO_FRAME_SAMPLES - got) * sizeof(int16_t));
            }
            write_mono_stereo_frame(mono_tx, CONVOAI_AUDIO_FRAME_SAMPLES, stereo_tx, true);
            continue;
        }

        if (s_pa_enabled) {
            pa_drain_and_close(stereo_tx);
        } else {
            set_pa_enabled(false);
        }
        s_dl_env = 0U;
        s_spk_vu_pct = 0U;
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

static void audio_rx_task(void *arg)
{
    (void)arg;
    static int16_t stereo_rx[CONVOAI_AUDIO_FRAME_SAMPLES * 2U];
    static int16_t mono_out[CONVOAI_AUDIO_FRAME_SAMPLES];
    int32_t hp_x_prev = 0;
    float hp_y_prev = 0.0f;

    for (;;) {
        if ((!s_live_streaming && !atomic_load(&s_local_uplink)) || !s_rx_chan || !s_mic_ready) {
            s_mic_vu_pct = 0U;
            s_mic_abs_avg = 0U;
            hp_x_prev = 0;
            hp_y_prev = 0.0f;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        size_t bytes_read = 0U;
        esp_err_t err = i2s_channel_read(s_rx_chan,
                                         stereo_rx,
                                         sizeof(stereo_rx),
                                         &bytes_read,
                                         pdMS_TO_TICKS(40));
        if (err != ESP_OK || bytes_read < 4U) {
            continue;
        }

        size_t frames = bytes_read / (2U * sizeof(int16_t));
        if (frames > CONVOAI_AUDIO_FRAME_SAMPLES) {
            frames = CONVOAI_AUDIO_FRAME_SAMPLES;
        }

        uint64_t sum_abs = 0ULL;
        for (size_t i = 0; i < frames; ++i) {
            /* Slot 0 = Primary Voice Microphone (MIC1) */
            int32_t x = (int32_t)stereo_rx[2U * i];
            /* DC-blocking high-pass filter (fc ~ 80 Hz @ 16kHz) */
            float y = (float)(x - hp_x_prev) + 0.968f * hp_y_prev;
            hp_x_prev = x;
            hp_y_prev = y;
            if (y > 32767.0f) y = 32767.0f;
            if (y < -32768.0f) y = -32768.0f;
            int16_t s = (int16_t)y;
            mono_out[i] = s;
            sum_abs += (uint64_t)((s < 0) ? -s : s);
        }

        uint32_t avg = (frames > 0U) ? (uint32_t)(sum_abs / frames) : 0U;
        s_mic_abs_avg = avg;

        if (s_mic_muted) {
            memset(mono_out, 0, frames * sizeof(int16_t));
            s_mic_vu_pct = 0U;
        } else {
            /* Double-talk acoustic echo suppression:
             * When speaker downlink is actively playing and mic energy is lower
             * than echo-coupling threshold, attenuate mic cleanly to prevent
             * AI self-interruption while keeping strong voice barge-in open. */
            uint32_t dl = s_dl_env;
            if (dl > 220U && avg < ((dl * 5U) / 4U + 200U)) {
                for (size_t i = 0; i < frames; ++i) {
                    mono_out[i] = (int16_t)(mono_out[i] / 6);
                }
            }
            uint32_t vu = (avg * 100U) / 4500U;
            if (vu > 100U) vu = 100U;
            s_mic_vu_pct = (uint8_t)vu;
        }

        convoai_audio_uplink_cb_t cb = s_uplink_cb;
        void *ctx = s_uplink_ctx;
        convoai_audio_uplink_cb_t local_cb = atomic_load(&s_local_uplink);
        if (local_cb && !s_live_streaming) {
            local_cb(mono_out, frames, NULL);
        } else if (cb && s_live_streaming) {
            cb(mono_out, frames, ctx);
        }
    }
}

esp_err_t convoai_audio_init(void)
{
    if (!s_ring_lock) {
        s_ring_lock = xSemaphoreCreateMutex();
    }
    if (!s_codec_i2c_lock) {
        s_codec_i2c_lock = xSemaphoreCreateMutex();
    }

    if (BOARD_PA_ENABLE_PIN != BOARD_PIN_NC) {
        gpio_config_t pa_cfg = {
            .pin_bit_mask = (1ULL << BOARD_PA_ENABLE_PIN),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&pa_cfg);
        set_pa_enabled(false);
    }

    s_dl_ring = (int16_t *)heap_caps_malloc(s_dl_capacity_samples * sizeof(int16_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_dl_ring) {
        s_dl_capacity_samples = DL_RING_FALLBACK_SAMPLES;
        s_dl_ring = (int16_t *)calloc(s_dl_capacity_samples, sizeof(int16_t));
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 480;
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2s_new_channel failed: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(CONVOAI_AUDIO_SAMPLE_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_I2S_PIN_MCLK,
            .bclk = BOARD_I2S_PIN_BCLK,
            .ws   = BOARD_I2S_PIN_WS,
            .dout = BOARD_I2S_PIN_DOUT,
            .din  = BOARD_I2S_PIN_DIN,
            .invert_flags = {false, false, false},
        },
    };

    if (i2s_channel_init_std_mode(s_tx_chan, &std_cfg) == ESP_OK) {
        (void)i2s_channel_enable(s_tx_chan);
    } else {
        s_tx_chan = NULL;
    }
    if (i2s_channel_init_std_mode(s_rx_chan, &std_cfg) == ESP_OK) {
        (void)i2s_channel_enable(s_rx_chan);
    } else {
        s_rx_chan = NULL;
    }

    i2c_master_bus_handle_t i2c_bus = opengnd_lcd_hil_get_i2c_bus();
    init_es8311(i2c_bus);
    init_es7210(i2c_bus);

    xTaskCreatePinnedToCore(audio_tx_task, "ca_aud_tx", 4096, NULL, 7, NULL, 0);
    xTaskCreatePinnedToCore(audio_rx_task, "ca_aud_rx", 4096, NULL, 7, NULL, 0);

    ESP_LOGI(TAG, "ConvoAI audio ready (dac=%d mic=%d)", s_dac_ready, s_mic_ready);
    return ESP_OK;
}

bool convoai_audio_is_dac_ready(void)
{
    return s_dac_ready && (s_tx_chan != NULL);
}

bool convoai_audio_is_mic_ready(void)
{
    return s_mic_ready && (s_rx_chan != NULL);
}

void convoai_audio_set_output_config(uint8_t volume, bool spk_muted)
{
    if (volume > 100U) volume = 100U;
    s_volume = volume;
    s_spk_muted = spk_muted;
    apply_es8311_hw_volume(s_volume, s_spk_muted);
}

void convoai_audio_set_mic_muted(bool mic_muted)
{
    s_mic_muted = mic_muted;
}

bool convoai_audio_is_mic_muted(void)
{
    return s_mic_muted;
}

esp_err_t convoai_audio_set_live_streaming(bool active,
                                           convoai_audio_uplink_cb_t uplink_cb,
                                           void *user_ctx)
{
    if (active) {
        convoai_audio_clear_downlink();
        s_uplink_cb = uplink_cb;
        s_uplink_ctx = user_ctx;
        s_live_streaming = true;
    } else {
        s_live_streaming = false;
        s_uplink_cb = NULL;
        s_uplink_ctx = NULL;
        convoai_audio_clear_downlink();
        s_mic_vu_pct = 0U;
        s_spk_vu_pct = 0U;
        s_dl_env = 0U;
    }
    return ESP_OK;
}

void convoai_audio_push_downlink_pcm16(const int16_t *pcm, size_t samples)
{
    if (!s_dl_ring || !pcm || samples == 0U || !s_ring_lock) {
        return;
    }
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    if (samples >= s_dl_capacity_samples) {
        pcm += (samples - s_dl_capacity_samples);
        samples = s_dl_capacity_samples;
        s_dl_head = 0U;
        s_dl_tail = 0U;
        s_dl_count = 0U;
    }
    if (s_dl_count + samples > s_dl_capacity_samples) {
        size_t drop = (s_dl_count + samples) - s_dl_capacity_samples;
        s_dl_tail = (s_dl_tail + drop) % s_dl_capacity_samples;
        s_dl_count -= drop;
    }
    for (size_t i = 0; i < samples; ++i) {
        s_dl_ring[s_dl_head] = pcm[i];
        s_dl_head = (s_dl_head + 1U) % s_dl_capacity_samples;
    }
    s_dl_count += samples;
    xSemaphoreGive(s_ring_lock);
}

void convoai_audio_push_downlink_adpcm(const uint8_t *buf, size_t len)
{
    adpcm_decoder_t decoder;
    if (!adpcm_init(&decoder, buf, len)) return;

    int16_t samples[CONVOAI_AUDIO_FRAME_SAMPLES];
    while (decoder.offset < len) {
        size_t count = adpcm_decode_frame(&decoder, buf, len, samples);
        convoai_audio_push_downlink_pcm16(samples, count);
    }
}

void convoai_audio_set_local_uplink(convoai_audio_uplink_cb_t callback)
{
    atomic_store(&s_local_uplink, callback);
}

esp_err_t convoai_audio_queue_usb_adpcm(uint8_t *data, size_t len)
{
    adpcm_decoder_t decoder;
    if (!adpcm_init(&decoder, data, len)) return ESP_ERR_INVALID_SIZE;
    if (!convoai_audio_is_dac_ready() || !s_ring_lock) return ESP_ERR_INVALID_STATE;
    if (s_spk_muted || s_volume == 0U) return ESP_ERR_NOT_ALLOWED;

    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    if (s_usb_audio_busy || s_live_streaming || atomic_load(&s_local_uplink)) {
        xSemaphoreGive(s_ring_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_usb_audio_busy = true;
    atomic_store(&s_usb_audio_cancel, false);
    s_usb_adpcm = data;
    s_usb_adpcm_len = len;
    xSemaphoreGive(s_ring_lock);
    return ESP_OK;
}

bool convoai_audio_usb_playing(void)
{
    if (!s_ring_lock) return false;
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    bool busy = s_usb_audio_busy;
    xSemaphoreGive(s_ring_lock);
    return busy;
}

void convoai_audio_cancel_usb(void)
{
    atomic_store(&s_usb_audio_cancel, true);
}

void convoai_audio_clear_downlink(void)
{
    if (!s_ring_lock) return;
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    s_dl_head = 0U;
    s_dl_tail = 0U;
    s_dl_count = 0U;
    xSemaphoreGive(s_ring_lock);
}

void convoai_audio_play_chime(convoai_chime_t chime)
{
    if (!s_dac_ready || s_spk_muted) return;
    s_pending_chime = chime;
}

void convoai_audio_get_vu(uint8_t *out_mic_pct, uint8_t *out_spk_pct)
{
    if (out_mic_pct) *out_mic_pct = s_mic_vu_pct;
    if (out_spk_pct) *out_spk_pct = s_spk_vu_pct;
}

uint32_t convoai_audio_get_last_mic_abs_avg(void)
{
    return s_mic_abs_avg;
}
