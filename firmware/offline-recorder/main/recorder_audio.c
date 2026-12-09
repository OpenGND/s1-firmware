/**
 * @file recorder_audio.c
 * @brief PocketNote Low-Power Recording & Local Playback Engine (ES8311 + ES7210 + I2S1)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "recorder_audio.h"
#include "recorder_asr.h"
#include "board_pins.h"
#include "opengnd_lcd_hil.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "pn_audio";

#define I2S_FRAME_SAMPLES       256U /* 16 ms @ 16kHz */
#define VU_PUSH_FRAME_DIV       3U   /* Push 1 VU bar every 48 ms */

static SemaphoreHandle_t s_aud_lock = NULL;
static SemaphoreHandle_t s_codec_i2c_lock = NULL;
static i2s_chan_handle_t s_tx_chan = NULL;
static i2s_chan_handle_t s_rx_chan = NULL;
static i2c_master_dev_handle_t s_es8311_dev = NULL;
static i2c_master_dev_handle_t s_es7210_dev = NULL;

static bool s_dac_ready = false;
static bool s_mic_ready = false;

static volatile bool s_recording = false;
static volatile bool s_playing = false;
static volatile bool s_play_paused = false;
static volatile uint8_t s_volume = 80U;
static volatile uint8_t s_rec_level_pct = 0U;

static uint8_t s_vu_bars[REC_VU_BAR_COUNT] = {0};
static uint8_t s_vu_frame_div = 0U;
static uint32_t s_vu_peak_accum = 0U;

/* Playback state (protected by s_aud_lock) */
static rec_wav_reader_t *s_play_reader = NULL;
static rec_file_info_t s_play_meta;
static volatile bool s_seek_pending = false;
static volatile uint32_t s_seek_target_sec = 0U;
static uint32_t s_play_pos_samples = 0U;

static void lock_aud(void)
{
    if (s_aud_lock) {
        xSemaphoreTake(s_aud_lock, portMAX_DELAY);
    }
}

static void unlock_aud(void)
{
    if (s_aud_lock) {
        xSemaphoreGive(s_aud_lock);
    }
}

static void set_pa_enabled(bool en)
{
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
        ESP_LOGW(TAG, "ES8311 DAC (0x%02X) not found on I2C1", BOARD_AUDIO_DAC_I2C_ADDR);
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
    codec_write_reg(s_es8311_dev, 0x00, 0x80); /* CSM power on (I2S Slave) */
    codec_write_reg(s_es8311_dev, 0x01, 0x3F); /* Enable MCLK/BCLK/DAC clocks */
    codec_write_reg(s_es8311_dev, 0x02, 0x00); /* 256*Fs MCLK divider */
    codec_write_reg(s_es8311_dev, 0x03, 0x10);
    codec_write_reg(s_es8311_dev, 0x04, 0x20);
    codec_write_reg(s_es8311_dev, 0x05, 0x00);
    codec_write_reg(s_es8311_dev, 0x06, 0x03);
    codec_write_reg(s_es8311_dev, 0x07, 0x00);
    codec_write_reg(s_es8311_dev, 0x08, 0xFF);
    codec_write_reg(s_es8311_dev, 0x09, 0x0C); /* 16-bit Philips I2S In */
    codec_write_reg(s_es8311_dev, 0x0A, 0x0C); /* 16-bit Philips I2S Out */
    codec_write_reg(s_es8311_dev, 0x0D, 0x01); /* Analog VMID/bias on */
    codec_write_reg(s_es8311_dev, 0x0E, 0x02);
    codec_write_reg(s_es8311_dev, 0x12, 0x00); /* Power up DAC */
    codec_write_reg(s_es8311_dev, 0x13, 0x10); /* Enable HP/Line driver */
    codec_write_reg(s_es8311_dev, 0x14, 0x1A);
    codec_write_reg(s_es8311_dev, 0x17, 0xBF);
    codec_write_reg(s_es8311_dev, 0x37, 0x08); /* Soft ramp */

    s_dac_ready = true;
    apply_es8311_hw_volume(s_volume, s_volume == 0U);
    ESP_LOGI(TAG, "ES8311 DAC ready at 0x%02X", BOARD_AUDIO_DAC_I2C_ADDR);
}

static void init_es7210(i2c_master_bus_handle_t bus)
{
    if (!bus || i2c_master_probe(bus, BOARD_AUDIO_ADC_I2C_ADDR, 50) != ESP_OK) {
        ESP_LOGW(TAG, "ES7210 ADC (0x%02X) not found on I2C1", BOARD_AUDIO_ADC_I2C_ADDR);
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
    codec_write_reg(s_es7210_dev, 0x00, 0x41); /* CSM on */
    codec_write_reg(s_es7210_dev, 0x01, 0x3F); /* Hold clocks off during setup */
    codec_write_reg(s_es7210_dev, 0x09, 0x30);
    codec_write_reg(s_es7210_dev, 0x0A, 0x30);
    codec_write_reg(s_es7210_dev, 0x23, 0x2A); /* HPF DC-blocking */
    codec_write_reg(s_es7210_dev, 0x22, 0x0A);
    codec_write_reg(s_es7210_dev, 0x21, 0x2A);
    codec_write_reg(s_es7210_dev, 0x20, 0x0A);
    codec_write_reg(s_es7210_dev, 0x08, 0x10); /* I2S Slave */
    codec_write_reg(s_es7210_dev, 0x11, 0x60); /* 16-bit Philips I2S */
    codec_write_reg(s_es7210_dev, 0x12, 0x00); /* 2-channel I2S (MIC1/MIC2) */
    codec_write_reg(s_es7210_dev, 0x40, 0x43); /* Analog VMID & bias */
    codec_write_reg(s_es7210_dev, 0x41, 0x70); /* MIC1/2 Bias 2.87V */
    codec_write_reg(s_es7210_dev, 0x42, 0x70);
    codec_write_reg(s_es7210_dev, 0x43, 0x1A); /* MIC1 PGA ON +30dB */
    codec_write_reg(s_es7210_dev, 0x44, 0x1A); /* MIC2 PGA ON +30dB */
    codec_write_reg(s_es7210_dev, 0x45, 0x00);
    codec_write_reg(s_es7210_dev, 0x46, 0x00);
    codec_write_reg(s_es7210_dev, 0x47, 0x08);
    codec_write_reg(s_es7210_dev, 0x48, 0x08);
    codec_write_reg(s_es7210_dev, 0x49, 0x08);
    codec_write_reg(s_es7210_dev, 0x4A, 0x08);
    codec_write_reg(s_es7210_dev, 0x07, 0x20);
    codec_write_reg(s_es7210_dev, 0x02, 0xC1); /* MCLK = 256*Fs */
    codec_write_reg(s_es7210_dev, 0x06, 0x00);
    codec_write_reg(s_es7210_dev, 0x4B, 0x00); /* Power up MIC1/2 */
    codec_write_reg(s_es7210_dev, 0x4C, 0xFF); /* Power down MIC3/4 */
    codec_write_reg(s_es7210_dev, 0x14, 0x03); /* Mute ADC3/4 */
    codec_write_reg(s_es7210_dev, 0x15, 0x00); /* Unmute ADC1/2 */
    codec_write_reg(s_es7210_dev, 0x01, 0x00); /* Enable ADC1/2 + I2S clocks */
    codec_write_reg(s_es7210_dev, 0x00, 0x71);
    codec_write_reg(s_es7210_dev, 0x00, 0x41); /* Start CSM */

    s_mic_ready = true;
    ESP_LOGI(TAG, "ES7210 Dual-Mic ADC ready at 0x%02X", BOARD_AUDIO_ADC_I2C_ADDR);
}

static void push_vu_sample_block(const int16_t *mono, size_t frames)
{
    if (!mono || frames == 0U) return;

    uint64_t sum_abs = 0ULL;
    for (size_t i = 0U; i < frames; ++i) {
        int32_t s = (int32_t)mono[i];
        int32_t av = (s < 0) ? -s : s;
        sum_abs += (uint64_t)av;
    }
    uint32_t avg = (uint32_t)(sum_abs / frames);
    uint32_t pct = (avg * 100U) / 4200U;
    if (pct > 100U) pct = 100U;
    s_rec_level_pct = (uint8_t)pct;

    if (pct > s_vu_peak_accum) {
        s_vu_peak_accum = pct;
    }
    s_vu_frame_div++;
    if (s_vu_frame_div >= VU_PUSH_FRAME_DIV) {
        uint8_t bar = (uint8_t)s_vu_peak_accum;
        if (bar < 4U) bar = 4U;
        lock_aud();
        memmove(&s_vu_bars[0], &s_vu_bars[1], REC_VU_BAR_COUNT - 1U);
        s_vu_bars[REC_VU_BAR_COUNT - 1U] = bar;
        unlock_aud();
        s_vu_frame_div = 0U;
        s_vu_peak_accum = 0U;
    }
}

static void write_playback_silence(int16_t *stereo_tx)
{
    if (!s_tx_chan || !s_dac_ready) return;
    memset(stereo_tx, 0, I2S_FRAME_SAMPLES * 2U * sizeof(int16_t));
    size_t bw = 0U;
    (void)i2s_channel_write(s_tx_chan, stereo_tx, I2S_FRAME_SAMPLES * 2U * sizeof(int16_t),
                            &bw, pdMS_TO_TICKS(40));
}

static void audio_worker_task(void *arg)
{
    (void)arg;
    static int16_t stereo_rx[I2S_FRAME_SAMPLES * 2U];
    static int16_t mono_rx[I2S_FRAME_SAMPLES];
    static int16_t mono_tx[I2S_FRAME_SAMPLES];
    static int16_t stereo_tx[I2S_FRAME_SAMPLES * 2U];

    for (;;) {
        /* 1. Active Mic Capture -> PSRAM Ring Buffer (PA IO45 strictly 0!) */
        if (s_recording) {
            set_pa_enabled(false);
            if (s_rx_chan && s_mic_ready) {
                size_t bytes_read = 0U;
                esp_err_t err = i2s_channel_read(s_rx_chan,
                                                 stereo_rx,
                                                 sizeof(stereo_rx),
                                                 &bytes_read,
                                                 pdMS_TO_TICKS(40));
                if (err == ESP_OK && bytes_read >= 4U) {
                    size_t frames = bytes_read / (2U * sizeof(int16_t));
                    if (frames > I2S_FRAME_SAMPLES) {
                        frames = I2S_FRAME_SAMPLES;
                    }
                    for (size_t i = 0U; i < frames; ++i) {
                        mono_rx[i] = stereo_rx[2U * i]; /* MIC1 Slot 0 */
                    }
                    recorder_storage_push_pcm(mono_rx, frames);
                    recorder_asr_push_pcm(mono_rx, frames);
                    push_vu_sample_block(mono_rx, frames);
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(16));
            }
            continue;
        }

        /* 2. Local Speaker Playback (.wav / .ognd) */
        if (s_playing) {
            if (s_play_paused) {
                set_pa_enabled(false);
                vTaskDelay(pdMS_TO_TICKS(30));
                continue;
            }

            lock_aud();
            rec_wav_reader_t *r = s_play_reader;
            if (!r || !s_tx_chan || !s_dac_ready) {
                s_playing = false;
                s_play_paused = false;
                if (s_play_reader) {
                    recorder_storage_close_wav_stream(s_play_reader);
                    s_play_reader = NULL;
                }
                unlock_aud();
                set_pa_enabled(false);
                continue;
            }

            if (s_seek_pending) {
                uint32_t tsec = s_seek_target_sec;
                s_seek_pending = false;
                if (recorder_storage_seek_wav_sec(r, tsec) == ESP_OK) {
                    s_play_pos_samples = tsec * REC_SAMPLE_RATE_HZ;
                }
            }

            int rd = recorder_storage_read_wav_pcm_bytes(r, (uint8_t *)mono_tx, sizeof(mono_tx));
            if (rd <= 0) {
                /* EOF or read error -> clean stop */
                recorder_storage_close_wav_stream(r);
                s_play_reader = NULL;
                s_playing = false;
                s_play_paused = false;
                s_play_pos_samples = 0U;
                s_rec_level_pct = 0U;
                unlock_aud();
                write_playback_silence(stereo_tx);
                set_pa_enabled(false);
                continue;
            }
            size_t samples = (size_t)rd / sizeof(int16_t);
            s_play_pos_samples += (uint32_t)samples;
            unlock_aud();

            set_pa_enabled(s_volume > 0U);
            int32_t gain_q8 = ((int32_t)s_volume * 256) / 100;
            for (size_t i = 0U; i < samples; ++i) {
                int32_t v = s_dac_ready ? (int32_t)mono_tx[i] : (((int32_t)mono_tx[i] * gain_q8) >> 8);
                if (v > 27500) {
                    float ex = (float)(v - 27500);
                    v = 27500 + (int32_t)((4000.0f * ex) / (ex + 4000.0f));
                } else if (v < -27500) {
                    float ex = (float)(-27500 - v);
                    v = -27500 - (int32_t)((4000.0f * ex) / (ex + 4000.0f));
                }
                if (v > 31500) v = 31500;
                if (v < -31500) v = -31500;
                stereo_tx[2U * i] = (int16_t)v;
                stereo_tx[2U * i + 1U] = (int16_t)v;
            }
            size_t bw = 0U;
            (void)i2s_channel_write(s_tx_chan, stereo_tx, samples * 2U * sizeof(int16_t),
                                    &bw, pdMS_TO_TICKS(100));
            push_vu_sample_block(mono_tx, samples);
            continue;
        }

        /* 3. Idle low-power state: PA strictly off */
        set_pa_enabled(false);
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}

/* -------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */
esp_err_t recorder_audio_init(void)
{
    if (!s_aud_lock) {
        s_aud_lock = xSemaphoreCreateMutex();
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

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(BOARD_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2s_new_channel(I2S%d) failed: %s", BOARD_I2S_PORT, esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(REC_SAMPLE_RATE_HZ),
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

    recorder_audio_clear_vu();
    xTaskCreate(audio_worker_task, "pn_audio", 6144, NULL, 6, NULL);
    ESP_LOGI(TAG, "Audio engine ready (dac=%d mic=%d, IO45 muted)", s_dac_ready, s_mic_ready);
    return ESP_OK;
}

esp_err_t recorder_audio_start_record(char *out_filename, size_t out_cap)
{
    if (s_recording) {
        return ESP_ERR_INVALID_STATE;
    }
    recorder_audio_stop_playback();
    set_pa_enabled(false);

    esp_err_t err = recorder_storage_start_recording(out_filename, out_cap);
    if (err != ESP_OK) {
        return err;
    }
    recorder_asr_on_record_start(out_filename);

    recorder_audio_clear_vu();
    s_rec_level_pct = 0U;
    s_recording = true;
    return ESP_OK;
}

esp_err_t recorder_audio_stop_record(char *out_saved_name, size_t out_cap, uint32_t *out_duration_sec)
{
    if (!s_recording) {
        return ESP_ERR_INVALID_STATE;
    }
    s_recording = false;
    set_pa_enabled(false);
    vTaskDelay(pdMS_TO_TICKS(50));
    s_rec_level_pct = 0U;
    recorder_asr_on_record_stop();

    return recorder_storage_stop_recording(out_saved_name, out_cap, out_duration_sec);
}

esp_err_t recorder_audio_start_playback(const char *filename)
{
    if (!filename || !filename[0] || s_recording) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_dac_ready || !s_tx_chan) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    recorder_audio_stop_playback();

    rec_file_info_t meta;
    memset(&meta, 0, sizeof(meta));
    if (!recorder_storage_find_file(filename, &meta)) {
        snprintf(meta.name, sizeof(meta.name), "%s", filename);
    }

    uint32_t dur = 0U;
    rec_wav_reader_t *r = recorder_storage_open_wav_stream(filename, NULL, NULL, &dur);
    if (!r) {
        return ESP_ERR_NOT_FOUND;
    }
    if (meta.duration_sec == 0U) {
        meta.duration_sec = dur;
    }

    recorder_audio_clear_vu();

    lock_aud();
    s_play_reader = r;
    s_play_meta = meta;
    s_play_pos_samples = 0U;
    s_seek_pending = false;
    s_play_paused = false;
    s_playing = true;
    unlock_aud();

    ESP_LOGI(TAG, "Playback started: '%s' (%lus, %u bookmarks)",
             meta.name, (unsigned long)meta.duration_sec, (unsigned)meta.bookmark_count);
    return ESP_OK;
}

void recorder_audio_toggle_pause(void)
{
    if (s_playing) {
        s_play_paused = !s_play_paused;
        if (s_play_paused) {
            set_pa_enabled(false);
        }
    }
}

void recorder_audio_stop_playback(void)
{
    s_playing = false;
    s_play_paused = false;
    set_pa_enabled(false);
    vTaskDelay(pdMS_TO_TICKS(50));

    lock_aud();
    if (s_play_reader) {
        recorder_storage_close_wav_stream(s_play_reader);
        s_play_reader = NULL;
    }
    memset(&s_play_meta, 0, sizeof(s_play_meta));
    s_play_pos_samples = 0U;
    s_rec_level_pct = 0U;
    unlock_aud();
}

void recorder_audio_seek_abs(uint32_t target_sec)
{
    lock_aud();
    if (s_playing && s_play_reader) {
        if (target_sec > s_play_meta.duration_sec) {
            target_sec = s_play_meta.duration_sec;
        }
        s_seek_target_sec = target_sec;
        s_seek_pending = true;
        s_play_pos_samples = target_sec * REC_SAMPLE_RATE_HZ;
    }
    unlock_aud();
}

void recorder_audio_seek_delta(int delta_sec)
{
    lock_aud();
    if (s_playing && s_play_reader) {
        int32_t cur = (int32_t)(s_play_pos_samples / REC_SAMPLE_RATE_HZ);
        int32_t nxt = cur + delta_sec;
        if (nxt < 0) nxt = 0;
        if ((uint32_t)nxt > s_play_meta.duration_sec) {
            nxt = (int32_t)s_play_meta.duration_sec;
        }
        s_seek_target_sec = (uint32_t)nxt;
        s_seek_pending = true;
        s_play_pos_samples = (uint32_t)nxt * REC_SAMPLE_RATE_HZ;
    }
    unlock_aud();
}

int32_t recorder_audio_jump_next_bookmark(void)
{
    int32_t target = -1;
    lock_aud();
    if (s_playing && s_play_reader && s_play_meta.bookmark_count > 0U) {
        uint32_t cur_sec = s_play_pos_samples / REC_SAMPLE_RATE_HZ;
        uint32_t chosen = s_play_meta.bookmarks_sec[0];
        for (uint8_t i = 0U; i < s_play_meta.bookmark_count; ++i) {
            if (s_play_meta.bookmarks_sec[i] > cur_sec + 1U) {
                chosen = s_play_meta.bookmarks_sec[i];
                break;
            }
        }
        s_seek_target_sec = chosen;
        s_seek_pending = true;
        s_play_pos_samples = chosen * REC_SAMPLE_RATE_HZ;
        target = (int32_t)chosen;
    }
    unlock_aud();
    return target;
}

void recorder_audio_set_volume(uint8_t volume)
{
    s_volume = (volume > 100U) ? 100U : volume;
    apply_es8311_hw_volume(s_volume, s_volume == 0U);
}

void recorder_audio_clear_vu(void)
{
    lock_aud();
    memset(s_vu_bars, 4, sizeof(s_vu_bars));
    unlock_aud();
    s_vu_frame_div = 0U;
    s_vu_peak_accum = 0U;
}

void recorder_audio_get_status(rec_audio_status_t *out_status)
{
    if (!out_status) return;
    memset(out_status, 0, sizeof(*out_status));
    lock_aud();
    out_status->dac_ready = s_dac_ready && (s_tx_chan != NULL);
    out_status->mic_ready = s_mic_ready && (s_rx_chan != NULL);
    out_status->recording = s_recording;
    out_status->playing = s_playing;
    out_status->play_paused = s_play_paused;
    snprintf(out_status->play_file, sizeof(out_status->play_file), "%s", s_play_meta.name);
    out_status->play_pos_sec = s_play_pos_samples / REC_SAMPLE_RATE_HZ;
    out_status->play_total_sec = s_play_meta.duration_sec;
    out_status->rec_level_pct = s_rec_level_pct;
    out_status->volume = s_volume;
    memcpy(out_status->vu_bars, s_vu_bars, sizeof(s_vu_bars));
    unlock_aud();
}
