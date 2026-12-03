/**
 * @file convoai_touch.c
 * @brief OpenGND SKU-01 Capacitive Touch Driver (CST226SE @ 0x5A on Shared I2C1)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "convoai_touch.h"
#include "board_pins.h"
#include "opengnd_lcd_hil.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "convoai_touch";

#define CST226SE_REG_DATA_H     0xD0
#define CST226SE_REG_DATA_L     0x00
#define CST226SE_CMD_CLEAR      0xAB

static i2c_master_dev_handle_t s_touch_dev = NULL;
static bool s_touch_ready = false;
static bool s_last_down = false;
static int s_last_x = 0;
static int s_last_y = 0;
static int64_t s_last_seen_down_us = 0;

esp_err_t convoai_touch_init(void)
{
    if (BOARD_TOUCH_PIN_INT != BOARD_PIN_NC) {
        gpio_config_t int_cfg = {
            .pin_bit_mask = (1ULL << BOARD_TOUCH_PIN_INT),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&int_cfg);
    }

    i2c_master_bus_handle_t bus = opengnd_lcd_hil_get_i2c_bus();
    if (!bus) {
        ESP_LOGW(TAG, "Shared I2C1 bus unavailable; touch disabled");
        return ESP_ERR_INVALID_STATE;
    }

    if (i2c_master_probe(bus, BOARD_TOUCH_I2C_ADDR, 50) != ESP_OK) {
        ESP_LOGW(TAG, "CST226SE (0x%02X) not detected on I2C1", BOARD_TOUCH_I2C_ADDR);
        return ESP_ERR_NOT_FOUND;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_TOUCH_I2C_ADDR,
        .scl_speed_hz = BOARD_I2C_FREQ_HZ,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &dev_cfg, &s_touch_dev);
    if (err != ESP_OK) {
        s_touch_dev = NULL;
        return err;
    }

    s_touch_ready = true;
    ESP_LOGI(TAG, "CST226SE ready @ 0x%02X (INT=IO%d)",
             BOARD_TOUCH_I2C_ADDR, BOARD_TOUCH_PIN_INT);
    return ESP_OK;
}

bool convoai_touch_is_ready(void)
{
    return s_touch_ready;
}

bool convoai_touch_poll(int *out_x, int *out_y, bool *out_down)
{
    if (!s_touch_ready || !s_touch_dev) {
        if (out_x) *out_x = 0;
        if (out_y) *out_y = 0;
        if (out_down) *out_down = false;
        return false;
    }

    int64_t now_us = esp_timer_get_time();
    bool int_low = (BOARD_TOUCH_PIN_INT != BOARD_PIN_NC) &&
                   (gpio_get_level((gpio_num_t)BOARD_TOUCH_PIN_INT) == 0);

    if (int_low || s_last_down) {
        static const uint8_t reg_read[2] = {CST226SE_REG_DATA_H, CST226SE_REG_DATA_L};
        static const uint8_t reg_clear[3] = {CST226SE_REG_DATA_H, CST226SE_REG_DATA_L, CST226SE_CMD_CLEAR};
        uint8_t buf[7] = {0};

        if (i2c_master_transmit_receive(s_touch_dev, reg_read, sizeof(reg_read),
                                        buf, sizeof(buf), 20) == ESP_OK &&
            buf[6] == CST226SE_CMD_CLEAR) {
            (void)i2c_master_transmit(s_touch_dev, reg_clear, sizeof(reg_clear), 20);

            uint8_t finger_num = buf[5] & 0x7FU;
            bool down = (buf[0] != CST226SE_CMD_CLEAR) &&
                        ((buf[0] & 0x0FU) == 0x06U) &&
                        (finger_num > 0U) &&
                        (buf[5] != 0x80U);

            if (down) {
                uint16_t raw_x = ((uint16_t)buf[1] << 4U) | ((buf[3] >> 4U) & 0x0FU);
                uint16_t raw_y = ((uint16_t)buf[2] << 4U) | (buf[3] & 0x0FU);

                int tx = (int)raw_y;
                int ty = (int)raw_x;
                if (tx < 0) tx = 0;
                if (tx >= OGND_LCD_W) tx = OGND_LCD_W - 1;
                if (ty < 0) ty = 0;
                if (ty >= OGND_LCD_H) ty = OGND_LCD_H - 1;
                ty = (OGND_LCD_H - 1) - ty;

                s_last_x = tx;
                s_last_y = ty;
                s_last_down = true;
                s_last_seen_down_us = now_us;
            } else {
                s_last_down = false;
            }
        } else if (s_last_down && !int_low && (now_us - s_last_seen_down_us) > 140000LL) {
            s_last_down = false;
        }
    }

    if (out_x) *out_x = s_last_x;
    if (out_y) *out_y = s_last_y;
    if (out_down) *out_down = s_last_down;
    return s_last_down;
}
