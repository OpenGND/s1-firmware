/**
 * @file opengnd_lcd_hil.h
 * @brief OpenGND SKU-01 NV3031A 320x240 IPS Canvas, Hardware Probe & USB/HTTP HIL Suite
 *
 * Provides:
 *   1. Verified NV3031A 320x240 landscape SPI3 @ 40 MHz display driver with
 *      shared IO9 hardware reset sequencing (MUST run before I2C1 CST226SE init),
 *      Octal PSRAM RGB565_BE framebuffer (153,600 B), and 320x16 DMA strip flush.
 *   2. Thread-safe 2D canvas primitives using the official OpenGND Signal Orange
 *      hardware palette (`AGENTS.md` Chapter 5) and standard 5x7 ASCII font.
 *   3. Safe shared-handle hardware self-test probe (PSRAM, IO7 latch, IO6 CHG,
 *      ADC1 CH3/CH4 light/battery, I2C1 ES8311/ES7210/CST226SE/CHT8325/AHT20).
 *   4. USB_SERIAL_JTAG HIL command listener (`@@HIL:PING@@`, `@@HIL:INFO@@`,
 *      `@@HIL:SHOT@@` 16-bit PackBits RLE + IEEE CRC32, `@@HIL:ACTION:<name>@@`,
 *      `@@HIL:REBOOT@@`, `@@HIL:REBOOT_DL@@`).
 *   5. Shared port-80 HTTP diagnostics endpoints:
 *        - `GET /api/v1/screen/capture.bmp` (24-bit top-down BMP, 230,454 B)
 *        - `GET /api/v1/hil/info` (JSON state + probe + fb_crc32)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef OPENGND_LCD_HIL_H
#define OPENGND_LCD_HIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OGND_LCD_W                  320
#define OGND_LCD_H                  240
#define OGND_LCD_PIXELS             (OGND_LCD_W * OGND_LCD_H)
#define OGND_LCD_FB_BYTES           (OGND_LCD_PIXELS * 2U)

/* Official OpenGND Hardware Screen Dark Palette (RGB565 LE; byte-swapped in s_fb)
 * Strictly NO tech-blue (#38BDF8 / 0x35FF) or cyber-purple drift! */
#define OGND_COL_BG                 0x0841U /* #090A0C */
#define OGND_COL_SURFACE            0x1082U /* #101216 */
#define OGND_COL_ELEVATED           0x10C4U /* #161920 */
#define OGND_COL_BORDER             0x2126U /* #232730 */
#define OGND_COL_ORANGE             0xFA80U /* #FF5500 */
#define OGND_COL_DARK_ORANGE        0x38A0U /* #381400 */
#define OGND_COL_GREEN              0x15D0U /* #10B981 */
#define OGND_COL_DARK_GREEN         0x09E3U /* #0A3C18 */
#define OGND_COL_AMBER              0xFCC1U /* #F59E0B */
#define OGND_COL_RED                0xEA28U /* #EF4444 */
#define OGND_COL_DARK_RED           0x5041U /* #500A0A */
#define OGND_COL_TEXT               0xF7BEU /* #F4F5F7 */
#define OGND_COL_MUTED              0x8C94U /* #8B93A1 */

/** Callback triggered by `@@HIL:ACTION:<name>@@` over USB Serial JTAG
 *  (supports standard `SIM_*` tokens as well as large `B64_EVENT:` / `B64_MCP:`
 *  base64-JSON payloads and up to 2047-byte `out_ui_state` / JSON responses). */
typedef bool (*opengnd_hil_action_cb_t)(const char *action_name,
                                        char *out_ui_state,
                                        size_t out_ui_state_len,
                                        void *user_ctx);

/** Initialization descriptor for `opengnd_lcd_hil_init()` */
typedef struct {
    const char               *fw_variant;            /**< e.g. "webota-recovery", "byok-ai-clock", "agent-hud" */
    const char               *fw_version;            /**< e.g. "1.2.0" */
    bool                      skip_direct_env_read;  /**< Set true if app owns periodic env_sensor polling */
    adc_oneshot_unit_handle_t shared_adc1_handle;    /**< Existing ADC_UNIT_1 handle to reuse, or NULL to allocate */
    opengnd_hil_action_cb_t   on_action;             /**< Optional handler for `@@HIL:ACTION:<name>@@` */
    void                     *action_user_ctx;       /**< User context forwarded to `on_action` */
    bool                      usb_only_mcp;          /**< Restrict voice-control actions to the built-in USB serial listener */
    bool                      skip_usb_serial_jtag;  /**< Set true when TinyUSB owns IO19/IO20 (skips USJ install/task) */
} opengnd_lcd_hil_config_t;

/** Snapshot of real hardware probe status */
typedef struct {
    bool     lcd_ready;
    size_t   psram_bytes;
    uint32_t psram_mb;
    int      io7_latch;
    int      io6_chg;
    bool     charging;
    int      light_raw;
    int      bat_raw;
    bool     es8311_ok;
    bool     es7210_ok;
    bool     cst226se_ok;
    bool     cht8325_ok;
    bool     aht20_ok;
    bool     env_valid;
    float    temp_c;
    float    rh_pct;
    char     env_sensor[16];
    char     env_addr[8];
} opengnd_hil_probe_t;

/**
 * @brief Initialize NV3031A LCD (with IO9 RST), PSRAM framebuffer, shared I2C1/ADC1
 *        hardware self-test probe, and USB_SERIAL_JTAG HIL listener task.
 */
esp_err_t opengnd_lcd_hil_init(const opengnd_lcd_hil_config_t *cfg);

/**
 * @brief Register `/api/v1/screen/capture.bmp` and `/api/v1/hil/info` on HTTP server.
 */
esp_err_t opengnd_lcd_hil_register_httpd(httpd_handle_t srv);

/** Write callback used by `opengnd_lcd_hil_dispatch_cmd()` to stream HIL protocol responses */
typedef void (*opengnd_hil_write_fn_t)(const void *data, size_t len, void *ctx);

/**
 * @brief Parse a single text line for an `@@HIL:<CMD>@@` command (`PING`, `INFO`,
 *        `SHOT`, `ACTION:<name>`, `REBOOT`, `REBOOT_DL`) and stream responses via `write_fn`.
 *
 * Shared by the built-in USB_SERIAL_JTAG listener and TinyUSB CDC callers when
 * `skip_usb_serial_jtag == true`.
 *
 * @return true if a valid `@@HIL:...@@` command was recognized and dispatched.
 */
bool opengnd_lcd_hil_dispatch_cmd(const char *line,
                                  opengnd_hil_write_fn_t write_fn,
                                  void *ctx);

/**
 * @brief Convenience wrapper around `opengnd_lcd_hil_dispatch_cmd()` that collects
 *        response bytes into `out_buf` (NUL-terminated).
 *
 * Note: `@@HIL:SHOT@@` frames can exceed 100 KB; streaming transports should
 * prefer `opengnd_lcd_hil_dispatch_cmd()`.
 *
 * @return Number of bytes written into `out_buf` (excluding NUL), or 0 if unmatched.
 */
size_t opengnd_lcd_hil_handle_cmd_line(const char *line,
                                       char *out_buf,
                                       size_t out_cap);

/**
 * @brief Re-sample live GPIO/ADC hardware probe fields and copy snapshot.
 */
esp_err_t opengnd_lcd_hil_refresh_probe(opengnd_hil_probe_t *out_probe);

/**
 * @brief Read cached hardware probe snapshot without triggering I2C/ADC transactions.
 */
void opengnd_lcd_hil_get_probe(opengnd_hil_probe_t *out_probe);

/**
 * @brief Return the shared I2C1 master bus handle acquired/created during init.
 */
i2c_master_bus_handle_t opengnd_lcd_hil_get_i2c_bus(void);

/**
 * @brief Return the shared ADC_UNIT_1 oneshot handle acquired/created during init.
 */
adc_oneshot_unit_handle_t opengnd_lcd_hil_get_adc1_handle(void);

/* --- Atomic Framebuffer Lock & 2D Canvas Primitives --- */
void opengnd_lcd_hil_lock(void);
void opengnd_lcd_hil_unlock(void);
uint16_t *opengnd_lcd_hil_get_fb(void);
void opengnd_lcd_hil_blit_rgb565_be(int x, int y, int w, int h, const uint16_t *src_be);
void opengnd_lcd_hil_clear(uint16_t color);
void opengnd_lcd_hil_fill_rect(int x, int y, int w, int h, uint16_t color);
void opengnd_lcd_hil_rect_border(int x, int y, int w, int h, int thickness, uint16_t color);
void opengnd_lcd_hil_draw_text(int x, int y, int scale, uint16_t color, const char *text);
void opengnd_lcd_hil_flush(void);
uint32_t opengnd_lcd_hil_get_fb_crc32(void);

/* --- Dynamic State & Extra JSON Fields Reported by @@HIL:INFO@@ --- */
void opengnd_lcd_hil_set_env(float temp_c, float rh_pct, bool valid);
void opengnd_lcd_hil_set_env_with_sensor(float temp_c, float rh_pct, bool valid,
                                         const char *sensor_name, const char *addr_hex);
void opengnd_lcd_hil_set_network(const char *ssid, const char *ip, bool is_ap);
void opengnd_lcd_hil_set_ui_state(const char *state);
void opengnd_lcd_hil_set_light_raw(int raw);
void opengnd_lcd_hil_set_extra_str(const char *key, const char *value);
void opengnd_lcd_hil_set_extra_int(const char *key, int value);
void opengnd_lcd_hil_set_extra_bool(const char *key, bool value);

#ifdef __cplusplus
}
#endif

#endif /* OPENGND_LCD_HIL_H */
