/**
 * @file opengnd_lcd_hil.c
 * @brief OpenGND SKU-01 NV3031A 320x240 Canvas, Shared Probe & USB/HTTP HIL Implementation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "opengnd_lcd_hil.h"
#include "opengnd_board_power.h"
#include "board_pins.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "driver/usb_serial_jtag.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_crc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "ognd_lcd_hil";

#define STRIP_ROWS              16U
#define HIL_EXTRA_MAX_SLOTS     80U
#define HIL_EXTRA_KEY_LEN       32U
#define HIL_EXTRA_STR_LEN       128U
#define HIL_RLE_MAX_BYTES       (160U * 1024U)
#define HIL_SHOT_CHUNK_BYTES    510U /* Multiple of 3 -> clean 680-char Base64 lines */
#define HIL_BMP_HEADER_BYTES    54U
#define HIL_BMP_PIXEL_BYTES     (OGND_LCD_PIXELS * 3U)
#define HIL_BMP_TOTAL_BYTES     (HIL_BMP_HEADER_BYTES + HIL_BMP_PIXEL_BYTES)

typedef enum {
    HIL_KV_STR = 0,
    HIL_KV_INT = 1,
    HIL_KV_BOOL = 2,
} hil_kv_type_t;

typedef struct {
    bool          used;
    hil_kv_type_t type;
    char          key[HIL_EXTRA_KEY_LEN];
    char          str_val[HIL_EXTRA_STR_LEN];
    char         *dyn_str;
    size_t        dyn_cap;
    int           int_val;
    bool          bool_val;
} hil_extra_kv_t;

/* Compact 5x7 ASCII Font (0x20..0x7E) aligned bit-for-bit with clock-ai-kvm */
static const uint8_t s_font5x7[][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},{0x14,0x7F,0x14,0x7F,0x14},
    {0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},{0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},
    {0x00,0x1C,0x22,0x41,0x00},{0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},{0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},{0x00,0x36,0x36,0x00,0x00},{0x00,0x56,0x36,0x00,0x00},
    {0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},{0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E},{0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},{0x3E,0x41,0x49,0x49,0x7A},
    {0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40},{0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},
    {0x63,0x14,0x08,0x14,0x63},{0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},{0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x7F,0x00},{0x04,0x02,0x01,0x02,0x04},{0x40,0x40,0x40,0x40,0x40},
    {0x00,0x01,0x02,0x04,0x00},{0x20,0x54,0x54,0x54,0x78},{0x7F,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},
    {0x38,0x44,0x44,0x48,0x7F},{0x38,0x54,0x54,0x54,0x18},{0x08,0x7E,0x09,0x01,0x02},{0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78},{0x00,0x44,0x7D,0x40,0x00},{0x20,0x40,0x44,0x3D,0x00},{0x7F,0x10,0x28,0x44,0x00},
    {0x00,0x41,0x7F,0x40,0x00},{0x7C,0x04,0x18,0x04,0x78},{0x7C,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},
    {0x7C,0x14,0x14,0x14,0x08},{0x08,0x14,0x14,0x18,0x7C},{0x7C,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20},{0x3C,0x40,0x40,0x20,0x7C},{0x1C,0x20,0x40,0x20,0x1C},{0x3C,0x40,0x30,0x40,0x3C},
    {0x44,0x28,0x10,0x28,0x44},{0x0C,0x50,0x50,0x50,0x3C},{0x44,0x64,0x54,0x4C,0x44},{0x00,0x08,0x36,0x41,0x00},
    {0x00,0x00,0x7F,0x00,0x00},{0x00,0x41,0x36,0x08,0x00},{0x10,0x08,0x08,0x10,0x08},
};

static bool s_initialized = false;
static SemaphoreHandle_t s_fb_mutex = NULL;
static SemaphoreHandle_t s_state_mutex = NULL;

static spi_device_handle_t s_lcd_spi = NULL;
static uint16_t *s_fb = NULL;         /* 320x240 RGB565_BE in PSRAM */
static uint16_t *s_dma_strip = NULL;  /* 320x16 strip in DMA RAM */
static bool s_lcd_ready = false;

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static adc_oneshot_unit_handle_t s_adc1 = NULL;
static bool s_adc1_ready = false;

static char s_fw_variant[32] = "sku01-fw";
static char s_fw_version[24] = "1.2.0";
static bool s_usb_only_mcp;
static char s_ui_state[32] = "BOOT";
static char s_net_ssid[64] = "";
static char s_net_ip[40] = "192.168.4.1";
static bool s_net_is_ap = true;

static opengnd_hil_probe_t s_probe = {
    .env_sensor = "none",
    .env_addr = "",
};
static hil_extra_kv_t s_extras[HIL_EXTRA_MAX_SLOTS];

static opengnd_hil_action_cb_t s_action_cb = NULL;
static void *s_action_ctx = NULL;
static bool s_skip_usb_serial_jtag = false;

/* -------------------------------------------------------------------------
 * Lock Helpers (Strict Ordering: s_fb_mutex -> s_state_mutex)
 * ------------------------------------------------------------------------- */
static void lock_fb(void)
{
    if (s_fb_mutex) {
        xSemaphoreTakeRecursive(s_fb_mutex, portMAX_DELAY);
    }
}

static void unlock_fb(void)
{
    if (s_fb_mutex) {
        xSemaphoreGiveRecursive(s_fb_mutex);
    }
}

static void lock_state(void)
{
    if (s_state_mutex) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    }
}

static void unlock_state(void)
{
    if (s_state_mutex) {
        xSemaphoreGive(s_state_mutex);
    }
}

/* -------------------------------------------------------------------------
 * 1. NV3031A SPI3 Low-Level Driver (40 MHz, Shared RST IO9)
 * ------------------------------------------------------------------------- */
static inline uint16_t bswap16(uint16_t c)
{
    return (uint16_t)((c >> 8U) | (c << 8U));
}

static void lcd_cmd(uint8_t cmd, const uint8_t *data, size_t len)
{
    if (!s_lcd_spi) {
        return;
    }
    spi_transaction_t t = {0};
    t.length = 8;
    t.tx_buffer = &cmd;
    gpio_set_level((gpio_num_t)BOARD_LCD_PIN_DC, 0);
    spi_device_polling_transmit(s_lcd_spi, &t);

    if (data && len > 0U) {
        spi_transaction_t d = {0};
        d.length = len * 8U;
        d.tx_buffer = data;
        gpio_set_level((gpio_num_t)BOARD_LCD_PIN_DC, 1);
        spi_device_polling_transmit(s_lcd_spi, &d);
    }
}

static void lcd_init_nv3031a(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << BOARD_LCD_PIN_DC) | (1ULL << BOARD_LCD_PIN_RST) | (1ULL << BOARD_LCD_PIN_BL),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level((gpio_num_t)BOARD_LCD_PIN_BL, (uint32_t)(!BOARD_LCD_BL_ACTIVE_LEVEL));

    spi_bus_config_t bus_cfg = {
        .mosi_io_num     = BOARD_LCD_PIN_MOSI,
        .miso_io_num     = BOARD_PIN_NC,
        .sclk_io_num     = BOARD_LCD_PIN_SCLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = OGND_LCD_W * STRIP_ROWS * 2U + 16U,
    };
    esp_err_t bus_err = spi_bus_initialize((spi_host_device_t)BOARD_LCD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (bus_err != ESP_OK && bus_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "SPI3 init failed (%s); running headless", esp_err_to_name(bus_err));
    } else {
        spi_device_interface_config_t dev_cfg = {
            .clock_speed_hz = BOARD_LCD_PIXEL_CLOCK_HZ,
            .mode           = 0,
            .spics_io_num   = BOARD_LCD_PIN_CS,
            .queue_size     = 4,
        };
        if (spi_bus_add_device((spi_host_device_t)BOARD_LCD_SPI_HOST, &dev_cfg, &s_lcd_spi) != ESP_OK) {
            ESP_LOGW(TAG, "SPI3 add device failed; running headless");
            s_lcd_spi = NULL;
        }
    }

    /* Hardware reset pulse on shared IO9 (MUST precede CST226SE I2C1 probe!) */
    gpio_set_level((gpio_num_t)BOARD_LCD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level((gpio_num_t)BOARD_LCD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    if (s_lcd_spi) {
        /* Verified SKU-01 NV3031A vendor init sequence */
        static const uint8_t s_0fd1[] = {0x06, 0x08};
        static const uint8_t s_061[]  = {0x07, 0x07};
        static const uint8_t s_073a[] = {0x70};
        static const uint8_t s_073b[] = {0x00};
        static const uint8_t s_062[]  = {0x00, 0x44, 0x40};
        static const uint8_t s_063[]  = {0x41, 0x07, 0x12, 0x12};
        static const uint8_t s_065[]  = {0x09, 0x17, 0x21};
        static const uint8_t s_066[]  = {0x09, 0x17, 0x21};
        static const uint8_t s_067[]  = {0x21, 0x40};
        static const uint8_t s_068[]  = {0x90, 0x30, 0x27, 0x21};
        static const uint8_t s_0b1[]  = {0x0F, 0x02, 0x01};
        static const uint8_t s_0b4[]  = {0x01};
        static const uint8_t s_0b5[]  = {0x02, 0x02, 0x0A, 0x14};
        static const uint8_t s_0b6[]  = {0x44, 0x01, 0x9F, 0x00, 0x02};
        static const uint8_t s_0df[]  = {0x11};
        static const uint8_t s_0e0[]  = {0x06, 0x05, 0x0D, 0x10, 0x10, 0x0F, 0x11, 0x16};
        static const uint8_t s_0e3[]  = {0x16, 0x11, 0x0F, 0x10, 0x10, 0x0D, 0x05, 0x06};
        static const uint8_t s_0e1[]  = {0x28, 0x6B};
        static const uint8_t s_0e4[]  = {0x6B, 0x27};
        static const uint8_t s_0e2[]  = {0x10, 0x20, 0x1F, 0x30, 0x33, 0x3A};
        static const uint8_t s_0e5[]  = {0x3C, 0x33, 0x30, 0x1F, 0x21, 0x10};
        static const uint8_t s_0e6[]  = {0x00, 0xFF};
        static const uint8_t s_0e7[]  = {0x01, 0x04, 0x03, 0x03, 0x00, 0x12};
        static const uint8_t s_0e8[]  = {0x00, 0x70, 0x00};
        static const uint8_t s_0ec[]  = {0x52};
        static const uint8_t s_0f1[]  = {0x01, 0x01, 0x02};
        static const uint8_t s_0f6[]  = {0x01, 0x30, 0x00, 0x00};
        static const uint8_t s_0fd2[] = {0xFA, 0xFC};
        static const uint8_t s_03a[]  = {0x55}; /* 16-bit RGB565 */
        static const uint8_t s_035[]  = {0x00}; /* TE on */
        static const uint8_t s_036[]  = {0x60}; /* Landscape 320x240 (MV|MX) */

        lcd_cmd(0xFD, s_0fd1, sizeof(s_0fd1));
        lcd_cmd(0x61, s_061, sizeof(s_061));
        lcd_cmd(0x73, s_073a, sizeof(s_073a));
        lcd_cmd(0x73, s_073b, sizeof(s_073b));
        lcd_cmd(0x62, s_062, sizeof(s_062));
        lcd_cmd(0x63, s_063, sizeof(s_063));
        lcd_cmd(0x65, s_065, sizeof(s_065));
        lcd_cmd(0x66, s_066, sizeof(s_066));
        lcd_cmd(0x67, s_067, sizeof(s_067));
        lcd_cmd(0x68, s_068, sizeof(s_068));
        lcd_cmd(0xB1, s_0b1, sizeof(s_0b1));
        lcd_cmd(0xB4, s_0b4, sizeof(s_0b4));
        lcd_cmd(0xB5, s_0b5, sizeof(s_0b5));
        lcd_cmd(0xB6, s_0b6, sizeof(s_0b6));
        lcd_cmd(0xDF, s_0df, sizeof(s_0df));
        lcd_cmd(0xE0, s_0e0, sizeof(s_0e0));
        lcd_cmd(0xE3, s_0e3, sizeof(s_0e3));
        lcd_cmd(0xE1, s_0e1, sizeof(s_0e1));
        lcd_cmd(0xE4, s_0e4, sizeof(s_0e4));
        lcd_cmd(0xE2, s_0e2, sizeof(s_0e2));
        lcd_cmd(0xE5, s_0e5, sizeof(s_0e5));
        lcd_cmd(0xE6, s_0e6, sizeof(s_0e6));
        lcd_cmd(0xE7, s_0e7, sizeof(s_0e7));
        lcd_cmd(0xE8, s_0e8, sizeof(s_0e8));
        lcd_cmd(0xEC, s_0ec, sizeof(s_0ec));
        lcd_cmd(0xF1, s_0f1, sizeof(s_0f1));
        lcd_cmd(0xF6, s_0f6, sizeof(s_0f6));
        lcd_cmd(0xFD, s_0fd2, sizeof(s_0fd2));
        lcd_cmd(0x3A, s_03a, sizeof(s_03a));
        lcd_cmd(0x35, s_035, sizeof(s_035));
        lcd_cmd(0x36, s_036, sizeof(s_036));
        lcd_cmd(0x20, NULL, 0); /* Inversion off */
        vTaskDelay(pdMS_TO_TICKS(120));
        lcd_cmd(0x11, NULL, 0); /* Sleep out */
        vTaskDelay(pdMS_TO_TICKS(120));
        lcd_cmd(0x29, NULL, 0); /* Display on */
    }

    s_fb = (uint16_t *)heap_caps_malloc(OGND_LCD_FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_fb) {
        s_fb = (uint16_t *)heap_caps_malloc(OGND_LCD_FB_BYTES, MALLOC_CAP_8BIT);
    }
    s_dma_strip = (uint16_t *)heap_caps_malloc(OGND_LCD_W * STRIP_ROWS * sizeof(uint16_t), MALLOC_CAP_DMA);

    if (s_fb) {
        opengnd_lcd_hil_clear(OGND_COL_BG);
    }
    if (s_fb && s_dma_strip && s_lcd_spi) {
        s_lcd_ready = true;
        opengnd_lcd_hil_flush();
        gpio_set_level((gpio_num_t)BOARD_LCD_PIN_BL, (uint32_t)BOARD_LCD_BL_ACTIVE_LEVEL);
        ESP_LOGI(TAG, "NV3031A 320x240 IPS initialized @ %u MHz (PSRAM FB=%p)",
                 (unsigned)(BOARD_LCD_PIXEL_CLOCK_HZ / 1000000U), (void *)s_fb);
    } else {
        ESP_LOGW(TAG, "Framebuffer active (s_fb=%p, dma=%p, spi=%p)", (void *)s_fb, (void *)s_dma_strip, (void *)s_lcd_spi);
    }
}

/* -------------------------------------------------------------------------
 * 2. 2D Canvas Primitives (RGB565_BE in PSRAM)
 * ------------------------------------------------------------------------- */
static void fill_rect_unlocked(int x, int y, int w, int h, uint16_t col)
{
    if (!s_fb) {
        return;
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > OGND_LCD_W) { w = OGND_LCD_W - x; }
    if (y + h > OGND_LCD_H) { h = OGND_LCD_H - y; }
    if (w <= 0 || h <= 0) {
        return;
    }

    uint16_t be = bswap16(col);
    for (int r = y; r < y + h; ++r) {
        uint16_t *row = &s_fb[r * OGND_LCD_W + x];
        for (int c = 0; c < w; ++c) {
            row[c] = be;
        }
    }
}

void opengnd_lcd_hil_lock(void)
{
    lock_fb();
}

void opengnd_lcd_hil_unlock(void)
{
    unlock_fb();
}

uint16_t *opengnd_lcd_hil_get_fb(void)
{
    return s_fb;
}

void opengnd_lcd_hil_blit_rgb565_be(int x, int y, int w, int h, const uint16_t *src_be)
{
    if (!s_fb || !src_be || w <= 0 || h <= 0) {
        return;
    }
    lock_fb();
    for (int r = 0; r < h; ++r) {
        int dy = y + r;
        if (dy < 0 || dy >= OGND_LCD_H) {
            continue;
        }
        int src_x0 = 0;
        int dst_x0 = x;
        int copy_w = w;
        if (dst_x0 < 0) {
            src_x0 = -dst_x0;
            copy_w += dst_x0;
            dst_x0 = 0;
        }
        if (dst_x0 + copy_w > OGND_LCD_W) {
            copy_w = OGND_LCD_W - dst_x0;
        }
        if (copy_w > 0) {
            memcpy(&s_fb[dy * OGND_LCD_W + dst_x0],
                   &src_be[r * w + src_x0],
                   (size_t)copy_w * sizeof(uint16_t));
        }
    }
    unlock_fb();
}

void opengnd_lcd_hil_clear(uint16_t color)
{
    lock_fb();
    fill_rect_unlocked(0, 0, OGND_LCD_W, OGND_LCD_H, color);
    unlock_fb();
}

void opengnd_lcd_hil_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    lock_fb();
    fill_rect_unlocked(x, y, w, h, color);
    unlock_fb();
}

void opengnd_lcd_hil_rect_border(int x, int y, int w, int h, int thickness, uint16_t color)
{
    if (thickness <= 0 || w <= 0 || h <= 0) {
        return;
    }
    lock_fb();
    fill_rect_unlocked(x, y, w, thickness, color);
    fill_rect_unlocked(x, y + h - thickness, w, thickness, color);
    fill_rect_unlocked(x, y, thickness, h, color);
    fill_rect_unlocked(x + w - thickness, y, thickness, h, color);
    unlock_fb();
}

void opengnd_lcd_hil_draw_text(int x, int y, int scale, uint16_t color, const char *text)
{
    if (!s_fb || !text || scale <= 0) {
        return;
    }
    lock_fb();
    int cx = x;
    for (size_t i = 0; text[i] != '\0'; ++i) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 0x20U || ch > 0x7EU) {
            ch = '?';
        }
        const uint8_t *glyph = s_font5x7[ch - 0x20U];
        for (int col_i = 0; col_i < 5; ++col_i) {
            uint8_t bits = glyph[col_i];
            for (int row_i = 0; row_i < 7; ++row_i) {
                if (bits & (1U << row_i)) {
                    fill_rect_unlocked(cx + col_i * scale, y + row_i * scale, scale, scale, color);
                }
            }
        }
        cx += 6 * scale;
        if (cx >= OGND_LCD_W - 4) {
            break;
        }
    }
    unlock_fb();
}

void opengnd_lcd_hil_flush(void)
{
    if (!s_lcd_ready || !s_fb || !s_dma_strip || !s_lcd_spi) {
        return;
    }
    lock_fb();
    const uint8_t col_win[4] = {0x00, 0x00, (uint8_t)((OGND_LCD_W - 1) >> 8), (uint8_t)((OGND_LCD_W - 1) & 0xFF)};
    const uint8_t row_win[4] = {0x00, 0x00, (uint8_t)((OGND_LCD_H - 1) >> 8), (uint8_t)((OGND_LCD_H - 1) & 0xFF)};
    lcd_cmd(0x2A, col_win, 4);
    lcd_cmd(0x2B, row_win, 4);
    lcd_cmd(0x2C, NULL, 0);

    gpio_set_level((gpio_num_t)BOARD_LCD_PIN_DC, 1);
    for (int y = 0; y < OGND_LCD_H; y += (int)STRIP_ROWS) {
        memcpy(s_dma_strip, &s_fb[y * OGND_LCD_W], OGND_LCD_W * STRIP_ROWS * sizeof(uint16_t));
        spi_transaction_t t = {
            .length    = OGND_LCD_W * STRIP_ROWS * 16U,
            .tx_buffer = s_dma_strip,
        };
        spi_device_polling_transmit(s_lcd_spi, &t);
    }
    unlock_fb();
}

uint32_t opengnd_lcd_hil_get_fb_crc32(void)
{
    if (!s_fb) {
        return 0U;
    }
    lock_fb();
    uint32_t crc = esp_crc32_le(0, (const uint8_t *)s_fb, OGND_LCD_FB_BYTES);
    unlock_fb();
    return crc;
}

/* -------------------------------------------------------------------------
 * 3. Shared Hardware Probe (I2C1 Reuse + ADC1 Reuse + GPIO/PSRAM)
 * ------------------------------------------------------------------------- */
static uint8_t crc8_sensirion_0x31(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x80U) ? (uint8_t)((crc << 1) ^ 0x31U) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

static void probe_i2c_and_env(bool skip_direct_env_read)
{
    if (BOARD_I2C_PIN_SDA == BOARD_PIN_NC || BOARD_I2C_PIN_SCL == BOARD_PIN_NC) {
        return;
    }

    i2c_master_bus_handle_t bus = NULL;
    if (i2c_master_get_bus_handle(BOARD_I2C_PORT_NUM, &bus) == ESP_OK && bus != NULL) {
        s_i2c_bus = bus;
        ESP_LOGI(TAG, "Reusing existing I2C%d master bus handle", BOARD_I2C_PORT_NUM);
    } else {
        i2c_master_bus_config_t bus_cfg = {
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .i2c_port = BOARD_I2C_PORT_NUM,
            .scl_io_num = BOARD_I2C_PIN_SCL,
            .sda_io_num = BOARD_I2C_PIN_SDA,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
            s_i2c_bus = NULL;
            return;
        }
    }

    bool es8311_ok   = (i2c_master_probe(s_i2c_bus, BOARD_AUDIO_DAC_I2C_ADDR, 50) == ESP_OK);
    bool es7210_ok   = (i2c_master_probe(s_i2c_bus, BOARD_AUDIO_ADC_I2C_ADDR, 50) == ESP_OK);
    bool cst226se_ok = (i2c_master_probe(s_i2c_bus, BOARD_TOUCH_I2C_ADDR, 50) == ESP_OK);
    bool cht8325_ok  = (i2c_master_probe(s_i2c_bus, BOARD_ENV_I2C_ADDR_PRIMARY, 50) == ESP_OK);
    bool aht20_ok    = (i2c_master_probe(s_i2c_bus, BOARD_ENV_I2C_ADDR_FALLBACK, 50) == ESP_OK);

    bool env_valid = false;
    float temp_c = 0.0f;
    float rh_pct = 0.0f;

    if (!skip_direct_env_read && (cht8325_ok || aht20_ok)) {
        uint8_t addr = cht8325_ok ? BOARD_ENV_I2C_ADDR_PRIMARY : BOARD_ENV_I2C_ADDR_FALLBACK;
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = addr,
            .scl_speed_hz = BOARD_I2C_FREQ_HZ,
        };
        i2c_master_dev_handle_t dev = NULL;
        if (i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &dev) == ESP_OK && dev != NULL) {
            if (cht8325_ok) {
                const uint8_t cmd[2] = {0x24, 0x00};
                uint8_t rx[6] = {0};
                if (i2c_master_transmit(dev, cmd, sizeof(cmd), 100) == ESP_OK) {
                    vTaskDelay(pdMS_TO_TICKS(150));
                    if (i2c_master_receive(dev, rx, sizeof(rx), 100) == ESP_OK &&
                        crc8_sensirion_0x31(&rx[0], 2) == rx[2] &&
                        crc8_sensirion_0x31(&rx[3], 2) == rx[5]) {
                        uint16_t raw_t = ((uint16_t)rx[0] << 8) | rx[1];
                        uint16_t raw_h = ((uint16_t)rx[3] << 8) | rx[4];
                        temp_c = -45.0f + (175.0f * (float)raw_t / 65535.0f);
                        rh_pct = 100.0f * ((float)raw_h / 65535.0f);
                        env_valid = true;
                    }
                }
            } else {
                uint8_t status = 0;
                if (i2c_master_receive(dev, &status, 1, 50) == ESP_OK && (status & 0x08U) == 0U) {
                    const uint8_t cal_cmd[3] = {0xBE, 0x08, 0x00};
                    i2c_master_transmit(dev, cal_cmd, sizeof(cal_cmd), 50);
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                const uint8_t cmd[3] = {0xAC, 0x33, 0x00};
                uint8_t rx[6] = {0};
                if (i2c_master_transmit(dev, cmd, sizeof(cmd), 100) == ESP_OK) {
                    vTaskDelay(pdMS_TO_TICKS(180));
                    if (i2c_master_receive(dev, rx, sizeof(rx), 100) == ESP_OK && (rx[0] & 0x80U) == 0U) {
                        uint32_t raw_h = ((uint32_t)rx[1] << 12) | ((uint32_t)rx[2] << 4) | ((rx[3] >> 4) & 0x0FU);
                        uint32_t raw_t = (((uint32_t)(rx[3] & 0x0FU)) << 16) | ((uint32_t)rx[4] << 8) | rx[5];
                        rh_pct = ((float)raw_h * 100.0f) / 1048576.0f;
                        temp_c = (((float)raw_t * 200.0f) / 1048576.0f) - 50.0f;
                        env_valid = true;
                    }
                }
            }
            i2c_master_bus_rm_device(dev);
        }
    }

    lock_state();
    s_probe.es8311_ok = es8311_ok;
    s_probe.es7210_ok = es7210_ok;
    s_probe.cst226se_ok = cst226se_ok;
    s_probe.cht8325_ok = cht8325_ok;
    s_probe.aht20_ok = aht20_ok;
    if (cht8325_ok) {
        snprintf(s_probe.env_sensor, sizeof(s_probe.env_sensor), "cht8325");
        snprintf(s_probe.env_addr, sizeof(s_probe.env_addr), "0x%02X", BOARD_ENV_I2C_ADDR_PRIMARY);
    } else if (aht20_ok) {
        snprintf(s_probe.env_sensor, sizeof(s_probe.env_sensor), "aht20");
        snprintf(s_probe.env_addr, sizeof(s_probe.env_addr), "0x%02X", BOARD_ENV_I2C_ADDR_FALLBACK);
    } else {
        snprintf(s_probe.env_sensor, sizeof(s_probe.env_sensor), "none");
        s_probe.env_addr[0] = '\0';
    }
    if (!skip_direct_env_read) {
        s_probe.env_valid = env_valid;
        s_probe.temp_c = temp_c;
        s_probe.rh_pct = rh_pct;
    }
    unlock_state();

    ESP_LOGI(TAG, "I2C1 Probe -> ES8311:%d ES7210:%d CST226SE:%d CHT8325:%d AHT20:%d",
             es8311_ok, es7210_ok, cst226se_ok, cht8325_ok, aht20_ok);
}

static void init_gpio_and_adc(adc_oneshot_unit_handle_t shared_adc1_handle)
{
    if (BOARD_BAT_CHG_STAT_PIN != BOARD_PIN_NC) {
        gpio_config_t io = {
            .pin_bit_mask = (1ULL << BOARD_BAT_CHG_STAT_PIN),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&io);
    }

    if (shared_adc1_handle != NULL) {
        s_adc1 = shared_adc1_handle;
        ESP_LOGI(TAG, "Reusing existing ADC_UNIT_1 handle");
    } else {
        adc_oneshot_unit_init_cfg_t unit_cfg = {
            .unit_id = ADC_UNIT_1,
            .ulp_mode = 0,
        };
        esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &s_adc1);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "adc_oneshot_new_unit(ADC_UNIT_1) returned %s", esp_err_to_name(err));
            s_adc1 = NULL;
        }
    }

    if (s_adc1 != NULL) {
        adc_oneshot_chan_cfg_t chan_cfg = {
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        adc_oneshot_config_channel(s_adc1, (adc_channel_t)BOARD_LIGHT_ADC_CHANNEL, &chan_cfg);
        adc_oneshot_config_channel(s_adc1, (adc_channel_t)BOARD_BAT_ADC_CHANNEL, &chan_cfg);
        s_adc1_ready = true;
    }
}

esp_err_t opengnd_lcd_hil_refresh_probe(opengnd_hil_probe_t *out_probe)
{
    size_t psram_sz = esp_psram_get_size();
    int io7 = (BOARD_PWR_HOLD_PIN != BOARD_PIN_NC) ? gpio_get_level((gpio_num_t)BOARD_PWR_HOLD_PIN) : 0;
    int io6 = (BOARD_BAT_CHG_STAT_PIN != BOARD_PIN_NC) ? gpio_get_level((gpio_num_t)BOARD_BAT_CHG_STAT_PIN) : 1;

    int light_raw = -1;
    int bat_raw = -1;
    if (s_adc1_ready && s_adc1 != NULL) {
        int val = 0;
        if (adc_oneshot_read(s_adc1, (adc_channel_t)BOARD_LIGHT_ADC_CHANNEL, &val) == ESP_OK) {
            light_raw = val;
        }
        if (adc_oneshot_read(s_adc1, (adc_channel_t)BOARD_BAT_ADC_CHANNEL, &val) == ESP_OK) {
            bat_raw = val;
        }
    }

    lock_state();
    s_probe.lcd_ready = s_lcd_ready;
    s_probe.psram_bytes = psram_sz;
    s_probe.psram_mb = (uint32_t)(psram_sz / (1024U * 1024U));
    s_probe.io7_latch = io7;
    s_probe.io6_chg = io6;
    s_probe.charging = (io6 == BOARD_BAT_CHG_ACTIVE_LEVEL);
    if (light_raw >= 0) {
        s_probe.light_raw = light_raw;
    }
    if (bat_raw >= 0) {
        s_probe.bat_raw = bat_raw;
    }
    if (out_probe) {
        *out_probe = s_probe;
    }
    unlock_state();
    return ESP_OK;
}

void opengnd_lcd_hil_get_probe(opengnd_hil_probe_t *out_probe)
{
    if (!out_probe) {
        return;
    }
    lock_state();
    *out_probe = s_probe;
    unlock_state();
}

i2c_master_bus_handle_t opengnd_lcd_hil_get_i2c_bus(void)
{
    return s_i2c_bus;
}

adc_oneshot_unit_handle_t opengnd_lcd_hil_get_adc1_handle(void)
{
    return s_adc1;
}

/* -------------------------------------------------------------------------
 * 4. Dynamic State & Extra JSON Fields
 * ------------------------------------------------------------------------- */
void opengnd_lcd_hil_set_env(float temp_c, float rh_pct, bool valid)
{
    lock_state();
    s_probe.env_valid = valid;
    s_probe.temp_c = temp_c;
    s_probe.rh_pct = rh_pct;
    unlock_state();
}

void opengnd_lcd_hil_set_env_with_sensor(float temp_c, float rh_pct, bool valid,
                                         const char *sensor_name, const char *addr_hex)
{
    lock_state();
    s_probe.env_valid = valid;
    s_probe.temp_c = temp_c;
    s_probe.rh_pct = rh_pct;
    if (sensor_name && sensor_name[0]) {
        snprintf(s_probe.env_sensor, sizeof(s_probe.env_sensor), "%s", sensor_name);
    }
    if (addr_hex) {
        snprintf(s_probe.env_addr, sizeof(s_probe.env_addr), "%s", addr_hex);
    }
    unlock_state();
}

void opengnd_lcd_hil_set_network(const char *ssid, const char *ip, bool is_ap)
{
    lock_state();
    if (ssid) {
        snprintf(s_net_ssid, sizeof(s_net_ssid), "%s", ssid);
    }
    if (ip && ip[0]) {
        snprintf(s_net_ip, sizeof(s_net_ip), "%s", ip);
    }
    s_net_is_ap = is_ap;
    unlock_state();
}

void opengnd_lcd_hil_set_ui_state(const char *state)
{
    if (!state || !state[0]) {
        return;
    }
    lock_state();
    snprintf(s_ui_state, sizeof(s_ui_state), "%s", state);
    unlock_state();
}

void opengnd_lcd_hil_set_light_raw(int raw)
{
    if (raw < 0) {
        return;
    }
    lock_state();
    s_probe.light_raw = raw;
    unlock_state();
}

static hil_extra_kv_t *find_or_alloc_extra_locked(const char *key)
{
    int free_idx = -1;
    for (size_t i = 0; i < HIL_EXTRA_MAX_SLOTS; ++i) {
        if (s_extras[i].used && strcmp(s_extras[i].key, key) == 0) {
            return &s_extras[i];
        }
        if (!s_extras[i].used && free_idx < 0) {
            free_idx = (int)i;
        }
    }
    if (free_idx >= 0) {
        hil_extra_kv_t *slot = &s_extras[free_idx];
        memset(slot, 0, sizeof(*slot));
        slot->used = true;
        snprintf(slot->key, sizeof(slot->key), "%s", key);
        return slot;
    }
    return NULL;
}

void opengnd_lcd_hil_set_extra_str(const char *key, const char *value)
{
    if (!key || !key[0]) {
        return;
    }
    const char *v = value ? value : "";
    size_t vlen = strlen(v);
    lock_state();
    hil_extra_kv_t *slot = find_or_alloc_extra_locked(key);
    if (slot) {
        slot->type = HIL_KV_STR;
        if (vlen < sizeof(slot->str_val)) {
            memcpy(slot->str_val, v, vlen + 1U);
            if (slot->dyn_str) {
                slot->dyn_str[0] = '\0';
            }
        } else {
            size_t need = vlen + 1U;
            if (!slot->dyn_str || slot->dyn_cap < need) {
                char *nbuf = (char *)heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!nbuf) {
                    nbuf = (char *)malloc(need);
                }
                if (nbuf) {
                    free(slot->dyn_str);
                    slot->dyn_str = nbuf;
                    slot->dyn_cap = need;
                }
            }
            if (slot->dyn_str && slot->dyn_cap >= need) {
                memcpy(slot->dyn_str, v, need);
            }
            snprintf(slot->str_val, sizeof(slot->str_val), "%s", v);
        }
    }
    unlock_state();
}

void opengnd_lcd_hil_set_extra_int(const char *key, int value)
{
    if (!key || !key[0]) {
        return;
    }
    lock_state();
    hil_extra_kv_t *slot = find_or_alloc_extra_locked(key);
    if (slot) {
        slot->type = HIL_KV_INT;
        slot->int_val = value;
    }
    unlock_state();
}

void opengnd_lcd_hil_set_extra_bool(const char *key, bool value)
{
    if (!key || !key[0]) {
        return;
    }
    lock_state();
    hil_extra_kv_t *slot = find_or_alloc_extra_locked(key);
    if (slot) {
        slot->type = HIL_KV_BOOL;
        slot->bool_val = value;
    }
    unlock_state();
}

/* -------------------------------------------------------------------------
 * 5. JSON Builder, PackBits16 RLE & Base64 Encoder
 * ------------------------------------------------------------------------- */
static char *hil_build_info_json_alloc(void)
{
    /* Lock FB before State to preserve strict lock hierarchy */
    lock_fb();
    uint32_t fb_crc = s_fb ? esp_crc32_le(0, (const uint8_t *)s_fb, OGND_LCD_FB_BYTES) : 0U;
    lock_state();

    char crc_hex[12];
    snprintf(crc_hex, sizeof(crc_hex), "%08lX", (unsigned long)fb_crc);

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        unlock_state();
        unlock_fb();
        return NULL;
    }

    cJSON_AddStringToObject(root, "fw_variant", s_fw_variant);
    cJSON_AddStringToObject(root, "fw_version", s_fw_version);
    cJSON_AddStringToObject(root, "ui_state", s_ui_state);
    cJSON_AddStringToObject(root, "fb_crc32", crc_hex);
    cJSON_AddNumberToObject(root, "width", OGND_LCD_W);
    cJSON_AddNumberToObject(root, "height", OGND_LCD_H);
    cJSON_AddBoolToObject(root, "lcd_ready", s_probe.lcd_ready);
    cJSON_AddNumberToObject(root, "psram_bytes", (double)s_probe.psram_bytes);
    cJSON_AddNumberToObject(root, "psram_mb", (double)s_probe.psram_mb);
    cJSON_AddNumberToObject(root, "io7_latch", (double)s_probe.io7_latch);
    cJSON_AddNumberToObject(root, "io6_chg", (double)s_probe.io6_chg);
    cJSON_AddBoolToObject(root, "charging", s_probe.charging);
    cJSON_AddBoolToObject(root, "pwr_sup", opengnd_power_is_supervisor_running());
    cJSON_AddBoolToObject(root, "rwdt_armed", opengnd_power_is_rwdt_armed());
    cJSON_AddNumberToObject(root, "light_raw", (double)s_probe.light_raw);
    cJSON_AddNumberToObject(root, "bat_raw", (double)s_probe.bat_raw);

    cJSON *i2c = cJSON_CreateObject();
    if (i2c) {
        cJSON_AddBoolToObject(i2c, "es8311", s_probe.es8311_ok);
        cJSON_AddBoolToObject(i2c, "es7210", s_probe.es7210_ok);
        cJSON_AddBoolToObject(i2c, "cst226se", s_probe.cst226se_ok);
        cJSON_AddBoolToObject(i2c, "cht8325", s_probe.cht8325_ok);
        cJSON_AddBoolToObject(i2c, "aht20", s_probe.aht20_ok);
        cJSON_AddItemToObject(root, "i2c", i2c);
    }

    cJSON *env = cJSON_CreateObject();
    if (env) {
        cJSON_AddBoolToObject(env, "valid", s_probe.env_valid);
        cJSON_AddStringToObject(env, "sensor", s_probe.env_sensor);
        cJSON_AddStringToObject(env, "addr", s_probe.env_addr);
        if (s_probe.env_valid && isfinite(s_probe.temp_c) && isfinite(s_probe.rh_pct)) {
            double t = (double)roundf(s_probe.temp_c * 100.0f) / 100.0;
            double h = (double)roundf(s_probe.rh_pct * 100.0f) / 100.0;
            cJSON_AddNumberToObject(env, "temp_c", t);
            cJSON_AddNumberToObject(env, "rh_pct", h);
        } else {
            cJSON_AddNumberToObject(env, "temp_c", 0.0);
            cJSON_AddNumberToObject(env, "rh_pct", 0.0);
        }
        cJSON_AddItemToObject(root, "env", env);
    }

    cJSON *net = cJSON_CreateObject();
    if (net) {
        cJSON_AddStringToObject(net, "ssid", s_net_ssid);
        cJSON_AddStringToObject(net, "ip", s_net_ip);
        cJSON_AddBoolToObject(net, "is_ap", s_net_is_ap);
        cJSON_AddItemToObject(root, "net", net);
    }

    cJSON *extra = cJSON_CreateObject();
    if (extra) {
        for (size_t i = 0; i < HIL_EXTRA_MAX_SLOTS; ++i) {
            const hil_extra_kv_t *kv = &s_extras[i];
            if (!kv->used) {
                continue;
            }
            if (kv->type == HIL_KV_STR) {
                const char *sv = (kv->dyn_str && kv->dyn_str[0] != '\0') ? kv->dyn_str : kv->str_val;
                cJSON_AddStringToObject(extra, kv->key, sv);
            } else if (kv->type == HIL_KV_INT) {
                cJSON_AddNumberToObject(extra, kv->key, (double)kv->int_val);
            } else {
                cJSON_AddBoolToObject(extra, kv->key, kv->bool_val);
            }
        }
        cJSON_AddItemToObject(root, "extra", extra);
    }

    unlock_state();
    unlock_fb();

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static size_t packbits16_encode(const uint16_t *pixels, size_t count, uint8_t *out, size_t out_cap)
{
    const uint8_t *raw = (const uint8_t *)pixels;
    size_t i = 0;
    size_t o = 0;

    while (i < count) {
        if ((i + 1U) < count && pixels[i] == pixels[i + 1U]) {
            size_t r = 2U;
            while ((i + r) < count && r < 128U && pixels[i + r] == pixels[i]) {
                r++;
            }
            if (o + 3U > out_cap) {
                return 0U;
            }
            out[o++] = (uint8_t)(0x80U | (uint8_t)(r - 1U));
            out[o++] = raw[i * 2U];
            out[o++] = raw[i * 2U + 1U];
            i += r;
        } else {
            size_t l = 1U;
            while ((i + l) < count && l < 128U) {
                if ((i + l + 1U) < count && pixels[i + l] == pixels[i + l + 1U]) {
                    break;
                }
                l++;
            }
            if (o + 1U + (2U * l) > out_cap) {
                return 0U;
            }
            out[o++] = (uint8_t)(l - 1U);
            memcpy(&out[o], &raw[i * 2U], l * 2U);
            o += l * 2U;
            i += l;
        }
    }
    return o;
}

static size_t base64_encode(const uint8_t *in, size_t in_len, char *out)
{
    static const char b64_tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < in_len; i += 3U) {
        size_t rem = in_len - i;
        uint32_t b0 = in[i];
        uint32_t b1 = (rem > 1U) ? in[i + 1U] : 0U;
        uint32_t b2 = (rem > 2U) ? in[i + 2U] : 0U;
        uint32_t triple = (b0 << 16U) | (b1 << 8U) | b2;
        out[o++] = b64_tbl[(triple >> 18U) & 0x3FU];
        out[o++] = b64_tbl[(triple >> 12U) & 0x3FU];
        out[o++] = (rem > 1U) ? b64_tbl[(triple >> 6U) & 0x3FU] : '=';
        out[o++] = (rem > 2U) ? b64_tbl[triple & 0x3FU] : '=';
    }
    out[o] = '\0';
    return o;
}

/* -------------------------------------------------------------------------
 * 6. Shared HIL Command Dispatcher & USB Serial JTAG Task (`@@HIL:...@@`)
 * ------------------------------------------------------------------------- */
static void emit_hil_bytes(opengnd_hil_write_fn_t write_fn, void *ctx, const void *data, size_t len)
{
    if (write_fn && data && len > 0U) {
        write_fn(data, len, ctx);
    }
}

static void usj_write_all(const void *data, size_t len, uint32_t timeout_ms)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t sent = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (sent < len) {
        int w = usb_serial_jtag_write_bytes(p + sent, len - sent, pdMS_TO_TICKS(50));
        if (w > 0) {
            sent += (size_t)w;
        } else {
            if (esp_timer_get_time() >= deadline) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
}

static void usj_write_cb(const void *data, size_t len, void *ctx)
{
    (void)ctx;
    usj_write_all(data, len, 1000);
}

static void handle_hil_shot(opengnd_hil_write_fn_t write_fn, void *ctx)
{
    if (!s_fb) {
        const char *err = "@@HIL_ERR:NO_FB@@\n";
        emit_hil_bytes(write_fn, ctx, err, strlen(err));
        return;
    }

    uint8_t *rle_buf = (uint8_t *)heap_caps_malloc(HIL_RLE_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rle_buf) {
        rle_buf = (uint8_t *)malloc(HIL_RLE_MAX_BYTES);
    }
    if (!rle_buf) {
        const char *err = "@@HIL_ERR:OOM_RLE@@\n";
        emit_hil_bytes(write_fn, ctx, err, strlen(err));
        return;
    }

    lock_fb();
    uint32_t crc = esp_crc32_le(0, (const uint8_t *)s_fb, OGND_LCD_FB_BYTES);
    size_t rle_len = packbits16_encode(s_fb, OGND_LCD_PIXELS, rle_buf, HIL_RLE_MAX_BYTES);
    unlock_fb();

    if (rle_len == 0U) {
        free(rle_buf);
        const char *err = "@@HIL_ERR:RLE_OVERFLOW@@\n";
        emit_hil_bytes(write_fn, ctx, err, strlen(err));
        return;
    }

    typedef struct {
        char line_hdr[96];
        char b64_buf[704];
        char data_line[768];
    } hil_shot_scratch_t;

    hil_shot_scratch_t *scratch = (hil_shot_scratch_t *)heap_caps_malloc(
        sizeof(*scratch), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!scratch) {
        scratch = (hil_shot_scratch_t *)malloc(sizeof(*scratch));
    }
    if (!scratch) {
        free(rle_buf);
        const char *err = "@@HIL_ERR:OOM_SHOT_LINE@@\n";
        emit_hil_bytes(write_fn, ctx, err, strlen(err));
        return;
    }

    esp_log_level_set("*", ESP_LOG_NONE);

    int hlen = snprintf(scratch->line_hdr, sizeof(scratch->line_hdr),
                        "@@HIL_FB_BEGIN:%d:%d:%08lX:%u@@\n",
                        OGND_LCD_W, OGND_LCD_H, (unsigned long)crc, (unsigned)rle_len);
    if (hlen > 0) {
        emit_hil_bytes(write_fn, ctx, scratch->line_hdr, (size_t)hlen);
    }

    for (size_t off = 0; off < rle_len; off += HIL_SHOT_CHUNK_BYTES) {
        size_t chunk = rle_len - off;
        if (chunk > HIL_SHOT_CHUNK_BYTES) {
            chunk = HIL_SHOT_CHUNK_BYTES;
        }
        base64_encode(rle_buf + off, chunk, scratch->b64_buf);
        int dlen = snprintf(scratch->data_line, sizeof(scratch->data_line),
                            "@@HIL_FB_DATA:%s@@\n", scratch->b64_buf);
        if (dlen > 0) {
            emit_hil_bytes(write_fn, ctx, scratch->data_line, (size_t)dlen);
        }
    }

    int elen = snprintf(scratch->line_hdr, sizeof(scratch->line_hdr),
                        "@@HIL_FB_END:%08lX@@\n", (unsigned long)crc);
    if (elen > 0) {
        emit_hil_bytes(write_fn, ctx, scratch->line_hdr, (size_t)elen);
    }

    if (!s_skip_usb_serial_jtag) {
        usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(500));
    }
    esp_log_level_set("*", ESP_LOG_INFO);
    free(scratch);
    free(rle_buf);
}

static void handle_hil_action(const char *act_name, const char *ack_name,
                              opengnd_hil_write_fn_t write_fn, void *ctx)
{
    char *reply_state = (char *)heap_caps_calloc(1, 2048U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!reply_state) {
        reply_state = (char *)calloc(1, 2048U);
    }
    if (!reply_state) {
        const char *err = "@@HIL_ERR:OOM_ACT@@\n";
        emit_hil_bytes(write_fn, ctx, err, strlen(err));
        return;
    }

    if (s_action_cb) {
        s_action_cb(act_name, reply_state, 2048U, s_action_ctx);
    }

    lock_state();
    if (reply_state[0] != '\0') {
        /* Preserve short UI state string for @@HIL_INFO@@; don't overwrite s_ui_state with JSON payloads */
        size_t rlen = strlen(reply_state);
        if (reply_state[0] != '{' && rlen < sizeof(s_ui_state)) {
            memcpy(s_ui_state, reply_state, rlen + 1U);
        }
    } else {
        size_t ulen = strnlen(s_ui_state, sizeof(s_ui_state) - 1U);
        memcpy(reply_state, s_ui_state, ulen);
        reply_state[ulen] = '\0';
    }
    unlock_state();

    size_t resp_cap = strlen(ack_name) + strlen(reply_state) + 32U;
    char *resp = (char *)heap_caps_malloc(resp_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!resp) {
        resp = (char *)malloc(resp_cap);
    }
    if (resp) {
        int n = snprintf(resp, resp_cap, "@@HIL_ACK:%s:%s@@\n", ack_name, reply_state);
        if (n > 0) {
            size_t send_len = ((size_t)n < resp_cap) ? (size_t)n : (resp_cap - 1U);
            emit_hil_bytes(write_fn, ctx, resp, send_len);
        }
        free(resp);
    }
    free(reply_state);
}

static void hil_deferred_reboot_task(void *arg)
{
    bool to_dl = ((uintptr_t)arg != 0U);
    vTaskDelay(pdMS_TO_TICKS(120));
    if (to_dl) {
        opengnd_reboot_to_usb_download();
    } else {
        opengnd_power_soft_reboot();
    }
    vTaskDelete(NULL);
}

static void trigger_hil_reboot(bool to_dl, bool defer_reboot)
{
    if (defer_reboot) {
        if (xTaskCreate(hil_deferred_reboot_task, "ognd_hil_rst", 4096,
                        (void *)(uintptr_t)(to_dl ? 1U : 0U), 5, NULL) == pdPASS) {
            return;
        }
    }
    if (!s_skip_usb_serial_jtag) {
        usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(250));
    }
    vTaskDelay(pdMS_TO_TICKS(40));
    if (to_dl) {
        opengnd_reboot_to_usb_download();
    } else {
        opengnd_power_soft_reboot();
    }
}

static bool process_hil_command_internal(const char *cmd,
                                         opengnd_hil_write_fn_t write_fn,
                                         void *ctx,
                                         bool defer_reboot)
{
    if (!cmd || !cmd[0]) {
        return false;
    }

    if (strcmp(cmd, "PING") == 0) {
        char resp[128];
        lock_state();
        int n = snprintf(resp, sizeof(resp),
                         "@@HIL_PONG:{\"fw\":\"%s\",\"ver\":\"%s\"}@@\n",
                         s_fw_variant, s_fw_version);
        unlock_state();
        if (n > 0) {
            emit_hil_bytes(write_fn, ctx, resp, (size_t)n);
        }
        return true;
    }

    if (strcmp(cmd, "INFO") == 0) {
        char *json_str = hil_build_info_json_alloc();
        if (json_str) {
            size_t jlen = strlen(json_str);
            char *pkt = (char *)heap_caps_malloc(jlen + 24U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!pkt) {
                pkt = (char *)malloc(jlen + 24U);
            }
            if (pkt) {
                int n = snprintf(pkt, jlen + 24U, "@@HIL_INFO:%s@@\n", json_str);
                if (n > 0) {
                    emit_hil_bytes(write_fn, ctx, pkt, (size_t)n);
                }
                free(pkt);
            }
            cJSON_free(json_str);
        }
        return true;
    }

    if (strcmp(cmd, "SHOT") == 0) {
        handle_hil_shot(write_fn, ctx);
        return true;
    }

    if (strncmp(cmd, "ACTION:", 7) == 0) {
        const char *action = cmd + 7;
        if (s_usb_only_mcp && write_fn != usj_write_cb &&
            (strncmp(action, "B64_MCP:", sizeof("B64_MCP:") - 1U) == 0 || strcmp(action, "SIM_TALK") == 0 ||
             strncmp(action, "SIM_TASK_GESTURE:", sizeof("SIM_TASK_GESTURE:") - 1U) == 0)) {
            return false;
        }
        const char *private_ack = NULL;
        if (strncmp(action, "WIFI_CONFIG:", sizeof("WIFI_CONFIG:") - 1U) == 0) {
            private_ack = "WIFI_CONFIG";
        } else if (strncmp(action, "CLOUD_CONFIG:", sizeof("CLOUD_CONFIG:") - 1U) == 0) {
            private_ack = "CLOUD_CONFIG";
        } else if (s_usb_only_mcp &&
                   strncmp(action, "LOCAL_INTERCOM_KEY:", sizeof("LOCAL_INTERCOM_KEY:") - 1U) == 0) {
            private_ack = "LOCAL_INTERCOM_KEY";
        }
        if (private_ack) {
            if (write_fn != usj_write_cb) return false;
            handle_hil_action(action, private_ack, write_fn, ctx);
        } else {
            handle_hil_action(action, action, write_fn, ctx);
        }
        return true;
    }

    if (strcmp(cmd, "REBOOT") == 0) {
        const char *ack = "@@HIL_ACK:REBOOT@@\n";
        emit_hil_bytes(write_fn, ctx, ack, strlen(ack));
        trigger_hil_reboot(false, defer_reboot);
        return true;
    }

    if (strcmp(cmd, "REBOOT_DL") == 0) {
        const char *ack = "@@HIL_ACK:REBOOT_DL@@\n";
        emit_hil_bytes(write_fn, ctx, ack, strlen(ack));
        trigger_hil_reboot(true, defer_reboot);
        return true;
    }

    return false;
}

static bool dispatch_cmd_internal(const char *line,
                                  opengnd_hil_write_fn_t write_fn,
                                  void *ctx,
                                  bool defer_reboot)
{
    if (!line) {
        return false;
    }
    const char *start = strstr(line, "@@HIL:");
    if (!start) {
        return false;
    }
    start += 6; /* skip "@@HIL:" */
    const char *end = strstr(start, "@@");
    if (!end || end <= start) {
        return false;
    }

    size_t clen = (size_t)(end - start);
    if (clen >= 4096U) {
        clen = 4095U;
    }

    char small_cmd[256];
    char *heap_cmd = NULL;
    char *cmd_buf = small_cmd;
    if (clen >= sizeof(small_cmd)) {
        heap_cmd = (char *)heap_caps_malloc(clen + 1U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!heap_cmd) {
            heap_cmd = (char *)malloc(clen + 1U);
        }
        if (!heap_cmd) {
            return false;
        }
        cmd_buf = heap_cmd;
    }

    memcpy(cmd_buf, start, clen);
    cmd_buf[clen] = '\0';

    bool handled = process_hil_command_internal(cmd_buf, write_fn, ctx, defer_reboot);
    free(heap_cmd);
    return handled;
}

bool opengnd_lcd_hil_dispatch_cmd(const char *line,
                                  opengnd_hil_write_fn_t write_fn,
                                  void *ctx)
{
    return dispatch_cmd_internal(line, write_fn, ctx, false);
}

typedef struct {
    char  *buf;
    size_t cap;
    size_t used;
} hil_buf_writer_ctx_t;

static void hil_buf_write_cb(const void *data, size_t len, void *ctx)
{
    hil_buf_writer_ctx_t *bw = (hil_buf_writer_ctx_t *)ctx;
    if (!bw || !bw->buf || bw->cap == 0U || !data || len == 0U) {
        return;
    }
    size_t avail = (bw->cap - 1U > bw->used) ? (bw->cap - 1U - bw->used) : 0U;
    size_t copy_n = (len < avail) ? len : avail;
    if (copy_n > 0U) {
        memcpy(bw->buf + bw->used, data, copy_n);
        bw->used += copy_n;
    }
    bw->buf[bw->used] = '\0';
}

size_t opengnd_lcd_hil_handle_cmd_line(const char *line,
                                       char *out_buf,
                                       size_t out_cap)
{
    if (!line || !out_buf || out_cap == 0U) {
        return 0U;
    }
    out_buf[0] = '\0';
    hil_buf_writer_ctx_t bctx = {
        .buf = out_buf,
        .cap = out_cap,
        .used = 0U,
    };
    if (!dispatch_cmd_internal(line, hil_buf_write_cb, &bctx, true)) {
        return 0U;
    }
    return bctx.used;
}

static void hil_usj_task(void *arg)
{
    (void)arg;
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t usj_cfg = {
            .tx_buffer_size = 4096,
            .rx_buffer_size = 4096,
        };
        esp_err_t err = usb_serial_jtag_driver_install(&usj_cfg);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "usb_serial_jtag_driver_install failed: %s", esp_err_to_name(err));
        }
    }

    static uint8_t rx_buf[256];
    static char line_buf[4096];
    size_t line_len = 0U;

    for (;;) {
        int r = usb_serial_jtag_read_bytes(rx_buf, sizeof(rx_buf), pdMS_TO_TICKS(50));
        if (r <= 0) {
            continue;
        }
        for (int i = 0; i < r; ++i) {
            char ch = (char)rx_buf[i];
            if (ch == '\r') {
                continue;
            }
            if (ch == '\n') {
                line_buf[line_len] = '\0';
                if (opengnd_lcd_hil_dispatch_cmd(line_buf, usj_write_cb, NULL)) {
                    usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(150));
                }
                line_len = 0U;
            } else if (line_len < sizeof(line_buf) - 1U) {
                line_buf[line_len++] = ch;
            } else {
                line_len = 0U;
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * 7. HTTP Endpoints (`/api/v1/screen/capture.bmp`, `/api/v1/hil/info`)
 * ------------------------------------------------------------------------- */
static void write_le16(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFU);
    dst[1] = (uint8_t)((v >> 8U) & 0xFFU);
}

static void write_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFU);
    dst[1] = (uint8_t)((v >> 8U) & 0xFFU);
    dst[2] = (uint8_t)((v >> 16U) & 0xFFU);
    dst[3] = (uint8_t)((v >> 24U) & 0xFFU);
}

static esp_err_t screen_capture_bmp_handler(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    if (!s_fb) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_send(req, "Framebuffer unavailable", HTTPD_RESP_USE_STRLEN);
    }

    uint8_t *bmp = (uint8_t *)heap_caps_malloc(HIL_BMP_TOTAL_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!bmp) {
        bmp = (uint8_t *)malloc(HIL_BMP_TOTAL_BYTES);
    }
    if (!bmp) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_send(req, "Out of memory", HTTPD_RESP_USE_STRLEN);
    }

    /* 54-byte Windows BMP header (24-bit uncompressed, top-down: height = -240) */
    memset(bmp, 0, HIL_BMP_HEADER_BYTES);
    bmp[0] = 'B';
    bmp[1] = 'M';
    write_le32(&bmp[2], HIL_BMP_TOTAL_BYTES);
    write_le32(&bmp[10], HIL_BMP_HEADER_BYTES);
    write_le32(&bmp[14], 40U);
    write_le32(&bmp[18], (uint32_t)OGND_LCD_W);
    write_le32(&bmp[22], (uint32_t)(int32_t)(-OGND_LCD_H));
    write_le16(&bmp[26], 1U);
    write_le16(&bmp[28], 24U);
    write_le32(&bmp[30], 0U);
    write_le32(&bmp[34], HIL_BMP_PIXEL_BYTES);
    write_le32(&bmp[38], 2835U);
    write_le32(&bmp[42], 2835U);

    lock_fb();
    uint8_t *dst = bmp + HIL_BMP_HEADER_BYTES;
    for (size_t i = 0; i < OGND_LCD_PIXELS; ++i) {
        uint16_t px = bswap16(s_fb[i]);
        uint8_t r5 = (uint8_t)((px >> 11U) & 0x1FU);
        uint8_t g6 = (uint8_t)((px >> 5U) & 0x3FU);
        uint8_t b5 = (uint8_t)(px & 0x1FU);
        dst[0] = (uint8_t)((b5 << 3U) | (b5 >> 2U));
        dst[1] = (uint8_t)((g6 << 2U) | (g6 >> 4U));
        dst[2] = (uint8_t)((r5 << 3U) | (r5 >> 2U));
        dst += 3;
    }
    unlock_fb();

    httpd_resp_set_type(req, "image/bmp");
    esp_err_t res = httpd_resp_send(req, (const char *)bmp, (ssize_t)HIL_BMP_TOTAL_BYTES);
    free(bmp);
    return res;
}

static esp_err_t hil_info_get_handler(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "application/json");

    char *json_str = hil_build_info_json_alloc();
    if (!json_str) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
    }
    esp_err_t res = httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
    cJSON_free(json_str);
    return res;
}

esp_err_t opengnd_lcd_hil_register_httpd(httpd_handle_t srv)
{
    if (!srv) {
        return ESP_ERR_INVALID_ARG;
    }
    const httpd_uri_t routes[] = {
        {.uri = "/api/v1/screen/capture.bmp", .method = HTTP_GET, .handler = screen_capture_bmp_handler, .user_ctx = NULL},
        {.uri = "/api/v1/hil/info",           .method = HTTP_GET, .handler = hil_info_get_handler,       .user_ctx = NULL},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        esp_err_t err = httpd_register_uri_handler(srv, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Register route %s returned %s", routes[i].uri, esp_err_to_name(err));
        }
    }
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * 8. Public Lifecycle Entrypoint
 * ------------------------------------------------------------------------- */
esp_err_t opengnd_lcd_hil_init(const opengnd_lcd_hil_config_t *cfg)
{
    if (s_initialized) {
        return ESP_OK;
    }

    s_fb_mutex = xSemaphoreCreateRecursiveMutex();
    s_state_mutex = xSemaphoreCreateMutex();
    if (!s_fb_mutex || !s_state_mutex) {
        return ESP_ERR_NO_MEM;
    }

    if (cfg) {
        if (cfg->fw_variant && cfg->fw_variant[0]) {
            snprintf(s_fw_variant, sizeof(s_fw_variant), "%s", cfg->fw_variant);
        }
        if (cfg->fw_version && cfg->fw_version[0]) {
            snprintf(s_fw_version, sizeof(s_fw_version), "%s", cfg->fw_version);
        }
        s_action_cb = cfg->on_action;
        s_action_ctx = cfg->action_user_ctx;
        s_skip_usb_serial_jtag = cfg->skip_usb_serial_jtag;
        s_usb_only_mcp = cfg->usb_only_mcp;
    } else {
        s_skip_usb_serial_jtag = false;
    }

    /* 1. Initialize NV3031A LCD first (IO9 RST pulse + 120ms wait before I2C1 CST226SE!) */
    lcd_init_nv3031a();

    /* 2. Probe shared I2C1 peripherals (reuses existing bus handle if already installed) */
    probe_i2c_and_env(cfg ? cfg->skip_direct_env_read : false);

    /* 3. Init/reuse ADC1 & sample PSRAM/IO7/IO6/ADC */
    init_gpio_and_adc(cfg ? cfg->shared_adc1_handle : NULL);
    opengnd_lcd_hil_refresh_probe(NULL);

    /* 4. Start USB Serial JTAG HIL listener unless TinyUSB owns IO19/IO20 */
    if (!s_skip_usb_serial_jtag) {
        BaseType_t ok = xTaskCreate(hil_usj_task, "ognd_hil_usj", 8192, NULL, 5, NULL);
        if (ok != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    } else {
        ESP_LOGI(TAG, "USB_SERIAL_JTAG HIL listener skipped (skip_usb_serial_jtag=true)");
    }

    s_initialized = true;
    ESP_LOGI(TAG, "OpenGND LCD+HIL initialized (%s v%s, PSRAM=%lu MB)",
             s_fw_variant, s_fw_version, (unsigned long)s_probe.psram_mb);
    return ESP_OK;
}
