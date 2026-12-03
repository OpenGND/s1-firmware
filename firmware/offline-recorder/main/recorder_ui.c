/**
 * @file recorder_ui.c
 * @brief PocketNote 320x240 Signal Orange UI, 48-Bar VU Meter, Touch Zones & LEDC Dimming
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "recorder_ui.h"
#include "recorder_asr.h"
#include "board_pins.h"
#include "opengnd_fw_switcher.h"
#include "opengnd_lcd_hil.h"
#include "opengnd_utf8_font.h"
#include "recorder_audio.h"
#include "recorder_storage.h"
#include "recorder_touch.h"

#include <stdio.h>
#include <string.h>

#include "driver/ledc.h"
#include "esp_timer.h"

#define BL_LEDC_MODE            LEDC_LOW_SPEED_MODE
#define BL_LEDC_TIMER           LEDC_TIMER_0
#define BL_LEDC_CHANNEL         LEDC_CHANNEL_0
#define BL_LEDC_DUTY_MAX        1023U
#define BL_DIM_DUTY             153U    /* ~15% power-saving duty */
#define BL_DIM_IDLE_US          15000000LL /* 15 seconds without touch while recording */

typedef enum {
    UI_VIEW_HOME = 0,
    UI_VIEW_LIST = 1,
} ui_view_t;

typedef enum {
    TZ_NONE = 0,
    TZ_WIFI_PILL,
    TZ_FX_CARD,
    TZ_REC_STOP_BTN,
    TZ_BOOKMARK_BTN,
    TZ_HOME_REC_BTN,
    TZ_HOME_LIST_BTN,
    TZ_HOME_WIFI_BTN,
    TZ_LIST_ROW_0,
    TZ_LIST_ROW_1,
    TZ_LIST_ROW_2,
    TZ_LIST_ROW_3,
    TZ_LIST_PLAY_BTN,
    TZ_LIST_DEL_BTN,
    TZ_LIST_WIFI_BTN,
    TZ_LIST_BACK_BTN,
    TZ_PLAY_SCRUB_BAR,
    TZ_PLAY_PAUSE_BTN,
    TZ_PLAY_NEXT_BM_BTN,
    TZ_PLAY_STOP_BTN,
} touch_zone_t;

static rec_ui_actions_t s_act = {0};
static ui_view_t s_view = UI_VIEW_HOME;
static volatile bool s_dirty = true;

static bool s_ledc_ready = false;
static bool s_screen_dimmed = false;
static int64_t s_last_activity_us = 0;

/* Network & Battery display state */
static bool s_wifi_active = false;
static char s_wifi_ip[40] = "";
static char s_wifi_ssid[64] = "";
static bool s_wifi_is_ap = true;

static int s_bat_mv = 4150;
static int s_bat_pct = 95;
static bool s_bat_chg = false;
static bool s_low_bat_protect = false;

/* Toast state */
static char s_toast[80] = "";
static int64_t s_toast_until_us = 0;
static ognd_lang_t s_ui_lang = OGND_LANG_EN;

/* List browsing & 2-step delete guard */
static int s_list_idx = 0;
static int s_list_scroll = 0;
static int s_delete_arm_idx = -1;
static int64_t s_delete_arm_until_us = 0;

/* Visual FX state (Spectrum peak-hold + Cassette reel phase + ASR Live mode) */
static rec_visual_mode_t s_vis_mode = REC_VIS_SPECTRUM;
static uint8_t s_peak_hold[REC_VU_BAR_COUNT] = {0};
static uint16_t s_reel_angle = 0U;

/* Touch tracking */
static bool s_touch_was_down = false;
static bool s_wake_consumed_touch = false;
static uint8_t s_release_streak = 0U;
static touch_zone_t s_pressed_zone = TZ_NONE;

/* -------------------------------------------------------------------------
 * LEDC Backlight PWM Control (`IO8`, 5000 Hz, 10-bit)
 * ------------------------------------------------------------------------- */
static void set_backlight_duty(uint32_t duty)
{
    if (!s_ledc_ready) return;
    if (duty > BL_LEDC_DUTY_MAX) duty = BL_LEDC_DUTY_MAX;
    (void)ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL, duty);
    (void)ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL);
}

void recorder_ui_wake_backlight(void)
{
    s_last_activity_us = esp_timer_get_time();
    if (s_screen_dimmed) {
        s_screen_dimmed = false;
        set_backlight_duty(BL_LEDC_DUTY_MAX);
        s_dirty = true;
    }
}

/* -------------------------------------------------------------------------
 * 2D Primitives & Pixel Icons (Strictly OGND_COL_* Palette)
 * ------------------------------------------------------------------------- */
static void fill_rounded_rect(uint16_t *fb_be, int x, int y, int w, int h, int r, uint16_t color_le)
{
    if (!fb_be || w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r == 0) {
        opengnd_lcd_hil_fill_rect(x, y, w, h, color_le);
        return;
    }
    uint16_t col_be = (uint16_t)((color_le >> 8U) | (color_le << 8U));
    int r2_4 = 4 * r * r;
    for (int dy = 0; dy < h; ++dy) {
        int py = y + dy;
        if (py < 0 || py >= OGND_LCD_H) continue;
        int inset = 0;
        int cy_rel = -1;
        if (dy < r) cy_rel = dy;
        else if (dy >= h - r) cy_rel = (h - 1) - dy;
        if (cy_rel >= 0) {
            int cy2 = 2 * r - 1 - 2 * cy_rel;
            int cy2_sq = cy2 * cy2;
            while (inset < r) {
                int cx2 = 2 * r - 1 - 2 * inset;
                if ((cx2 * cx2 + cy2_sq) <= r2_4) break;
                inset++;
            }
        }
        int x0 = x + inset;
        int x1 = x + w - inset;
        if (x0 < 0) x0 = 0;
        if (x1 > OGND_LCD_W) x1 = OGND_LCD_W;
        uint16_t *row = &fb_be[py * OGND_LCD_W];
        for (int px = x0; px < x1; ++px) {
            row[px] = col_be;
        }
    }
}

static void draw_rounded_card(uint16_t *fb_be,
                              int x, int y, int w, int h, int r,
                              uint16_t bg_col, uint16_t border_col)
{
    if (w <= 2 || h <= 2) {
        fill_rounded_rect(fb_be, x, y, w, h, r, border_col);
        return;
    }
    fill_rounded_rect(fb_be, x, y, w, h, r, border_col);
    fill_rounded_rect(fb_be, x + 1, y + 1, w - 2, h - 2, (r > 1) ? (r - 1) : 0, bg_col);
}

static void draw_centered_utf8_btn(uint16_t *fb,
                                   int x, int y, int w, int h,
                                   uint16_t bg_col, uint16_t border_col, uint16_t text_col,
                                   const char *label)
{
    draw_rounded_card(fb, x, y, w, h, 8, bg_col, border_col);
    int tw = opengnd_utf8_measure_width(label);
    int tx = x + (w - tw) / 2;
    if (tx < x + 4) tx = x + 4;
    int ty = y + (h - OGND_UTF8_FONT_HEIGHT) / 2;
    opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, tx, ty, w - 8, text_col, label);
}

static void draw_flag_icon(int x, int y, uint16_t pole_col, uint16_t flag_col)
{
    opengnd_lcd_hil_fill_rect(x, y, 2, 12, pole_col);
    opengnd_lcd_hil_fill_rect(x + 2, y, 7, 5, flag_col);
    opengnd_lcd_hil_fill_rect(x + 2, y + 5, 5, 2, flag_col);
}

static void draw_battery_icon(int x, int y, int pct, bool charging, uint16_t col)
{
    opengnd_lcd_hil_rect_border(x, y + 2, 14, 9, 1, col);
    opengnd_lcd_hil_fill_rect(x + 14, y + 4, 2, 5, col);
    int fill_w = (pct * 10) / 100;
    if (fill_w < 1 && pct > 0) fill_w = 1;
    if (fill_w > 10) fill_w = 10;
    if (fill_w > 0) {
        opengnd_lcd_hil_fill_rect(x + 2, y + 4, fill_w, 5, charging ? OGND_COL_GREEN : col);
    }
}

static void fmt_hhmmss(uint32_t total_sec, char *out, size_t cap)
{
    uint32_t h = total_sec / 3600U;
    uint32_t m = (total_sec % 3600U) / 60U;
    uint32_t s = total_sec % 60U;
    snprintf(out, cap, "%02lu:%02lu:%02lu",
             (unsigned long)h, (unsigned long)m, (unsigned long)s);
}

static void fmt_mmss(uint32_t total_sec, char *out, size_t cap)
{
    uint32_t m = total_sec / 60U;
    uint32_t s = total_sec % 60U;
    snprintf(out, cap, "%02lu:%02lu", (unsigned long)m, (unsigned long)s);
}

static void fmt_size_human(uint32_t bytes, char *out, size_t cap)
{
    if (bytes >= 1024U * 1024U) {
        snprintf(out, cap, "%.1fMB", (double)bytes / (1024.0 * 1024.0));
    } else {
        uint32_t kb = (bytes + 512U) / 1024U;
        if (kb < 1U && bytes > 0U) kb = 1U;
        snprintf(out, cap, "%luKB", (unsigned long)kb);
    }
}

static void draw_top_status_bar(uint16_t *fb, const rec_storage_status_t *st, ognd_lang_t lang)
{
    /* 1. Storage Pill (x=6, y=3, w=132, h=22) */
    char stor_txt[32];
    uint16_t stor_dot = OGND_COL_RED;
    uint16_t stor_txt_col = OGND_COL_TEXT;
    if (st->tier == REC_STORAGE_SDCARD) {
        stor_dot = OGND_COL_GREEN;
        if (st->free_kb >= 1024U * 1024U) {
            snprintf(stor_txt, sizeof(stor_txt),
                     ognd_i18n_pick(lang, "TF · %.1f GB", "TF 卡 · %.1f GB", "TF 卡 · %.1f GB"),
                     (double)st->free_kb / (1024.0 * 1024.0));
        } else {
            snprintf(stor_txt, sizeof(stor_txt),
                     ognd_i18n_pick(lang, "TF · %lu MB", "TF 卡 · %lu MB", "TF 卡 · %lu MB"),
                     (unsigned long)(st->free_kb / 1024U));
        }
    } else if (st->tier == REC_STORAGE_FLASH) {
        stor_dot = OGND_COL_AMBER;
        stor_txt_col = OGND_COL_AMBER;
        snprintf(stor_txt, sizeof(stor_txt), "%s",
                 ognd_i18n_pick(lang, "Flash · 1 MB", "内置闪念 · 1 MB", "內建儲存 · 1 MB"));
    } else {
        snprintf(stor_txt, sizeof(stor_txt), "%s",
                 ognd_i18n_pick(lang, "No Storage", "无可用存储", "無可用儲存"));
    }
    draw_rounded_card(fb, 6, 3, 132, 22, 6, OGND_COL_SURFACE, OGND_COL_BORDER);
    fill_rounded_rect(fb, 12, 11, 6, 6, 3, stor_dot);
    opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 22, 6, 112, stor_txt_col, stor_txt);

    /* 2. Wi-Fi / Live ASR Status Pill (x=142, y=3, w=116, h=22) */
    char net_txt[28];
    uint16_t net_bg = OGND_COL_SURFACE;
    uint16_t net_bd = OGND_COL_BORDER;
    uint16_t net_fg = OGND_COL_MUTED;
    rec_asr_live_t asr_top;
    recorder_asr_get_live(&asr_top);
    if (st->recording && s_wifi_active && !s_wifi_is_ap && asr_top.enabled && asr_top.configured) {
        bool is_cloud = (asr_top.state == REC_ASR_STATE_ACTIVE_CLOUD || asr_top.state == REC_ASR_STATE_SENDING_CLOUD);
        snprintf(net_txt, sizeof(net_txt), "%s", is_cloud ? "ASR CLOUD" : "ASR LAN");
        net_bg = is_cloud ? OGND_COL_DARK_ORANGE : OGND_COL_DARK_GREEN;
        net_bd = is_cloud ? OGND_COL_ORANGE : OGND_COL_GREEN;
        net_fg = is_cloud ? OGND_COL_ORANGE : OGND_COL_GREEN;
    } else if (st->recording || !s_wifi_active) {
        snprintf(net_txt, sizeof(net_txt), "%s",
                 ognd_i18n_pick(lang, "OFFLINE", "OFFLINE 省电中", "OFFLINE 省電中"));
        net_fg = OGND_COL_MUTED;
    } else if (s_wifi_is_ap) {
        snprintf(net_txt, sizeof(net_txt), "AP 192.168.4.1");
        net_bg = OGND_COL_DARK_ORANGE;
        net_bd = OGND_COL_ORANGE;
        net_fg = OGND_COL_ORANGE;
    } else {
        snprintf(net_txt, sizeof(net_txt), "%s",
                 ognd_i18n_pick(lang, "STA Online", "STA 同步在线", "STA 同步在線"));
        net_bg = OGND_COL_DARK_GREEN;
        net_bd = OGND_COL_GREEN;
        net_fg = OGND_COL_GREEN;
    }
    draw_rounded_card(fb, 142, 3, 116, 22, 6, net_bg, net_bd);
    int nw = opengnd_utf8_measure_width(net_txt);
    int nx = 142 + (116 - nw) / 2;
    if (nx < 146) nx = 146;
    opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, nx, 6, 108, net_fg, net_txt);

    /* 3. Battery Pill (x=262, y=3, w=52, h=22) */
    uint16_t bat_col = OGND_COL_GREEN;
    if (s_low_bat_protect || s_bat_pct <= 15) bat_col = OGND_COL_RED;
    else if (s_bat_pct <= 35 && !s_bat_chg) bat_col = OGND_COL_AMBER;
    draw_rounded_card(fb, 262, 3, 52, 22, 6, OGND_COL_SURFACE,
                      s_low_bat_protect ? OGND_COL_RED : OGND_COL_BORDER);
    draw_battery_icon(266, 8, s_bat_pct, s_bat_chg, bat_col);
    char bat_txt[8];
    snprintf(bat_txt, sizeof(bat_txt), "%d%%", s_bat_pct);
    opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 283, 8, 30, bat_col, bat_txt);

    opengnd_lcd_hil_fill_rect(8, 28, 304, 1, OGND_COL_BORDER);
}

static void draw_circle_outline(uint16_t *fb_be, int cx, int cy, int r, uint16_t col_le)
{
    uint16_t col_be = (uint16_t)((col_le >> 8U) | (col_le << 8U));
    int x = r, y = 0, err = 1 - x;
    while (x >= y) {
        const int pts[8][2] = {
            {cx + x, cy + y}, {cx + y, cy + x}, {cx - y, cy + x}, {cx - x, cy + y},
            {cx - x, cy - y}, {cx - y, cy - x}, {cx + y, cy - x}, {cx + x, cy - y},
        };
        for (int i = 0; i < 8; ++i) {
            int px = pts[i][0], py = pts[i][1];
            if (px >= 0 && px < OGND_LCD_W && py >= 0 && py < OGND_LCD_H) {
                fb_be[py * OGND_LCD_W + px] = col_be;
            }
        }
        y++;
        if (err < 0) err += 2 * y + 1;
        else { x--; err += 2 * (y - x + 1); }
    }
}

static void draw_line_2d(uint16_t *fb_be, int x0, int y0, int x1, int y1, uint16_t col_le)
{
    uint16_t col_be = (uint16_t)((col_le >> 8U) | (col_le << 8U));
    int dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    int sx = (x0 < x1) ? 1 : -1;
    int dy = -((y1 > y0) ? (y1 - y0) : (y0 - y1));
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;
    while (true) {
        if (x0 >= 0 && x0 < OGND_LCD_W && y0 >= 0 && y0 < OGND_LCD_H) {
            fb_be[y0 * OGND_LCD_W + x0] = col_be;
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void draw_fx_spectrum(uint16_t *fb, int x, int y, int w, int h,
                             const uint8_t *bars, bool active_orange)
{
    draw_rounded_card(fb, x, y, w, h, 8, OGND_COL_SURFACE,
                      active_orange ? OGND_COL_ORANGE : OGND_COL_BORDER);

    int inner_w = REC_VU_BAR_COUNT * 6 - 2; /* 286px */
    int start_x = x + (w - inner_w) / 2;
    int baseline_y = y + h - 6;
    int max_bar_h = h - 14;

    for (size_t i = 0U; i < REC_VU_BAR_COUNT; ++i) {
        uint8_t pct = bars[i];
        if (pct > 100U) pct = 100U;
        if (pct >= s_peak_hold[i]) {
            s_peak_hold[i] = pct;
        } else if (s_peak_hold[i] > 3U) {
            s_peak_hold[i] = (uint8_t)(s_peak_hold[i] - 3U);
        } else {
            s_peak_hold[i] = 0U;
        }

        int bh = (pct * max_bar_h) / 100;
        if (bh < 3) bh = 3;
        uint16_t bcol = OGND_COL_BORDER;
        if (active_orange) {
            if (pct >= 82U) bcol = OGND_COL_RED;
            else if (pct >= 45U) bcol = OGND_COL_ORANGE;
            else if (pct >= 18U) bcol = OGND_COL_AMBER;
            else if (pct > 5U) bcol = OGND_COL_GREEN;
            else bcol = OGND_COL_MUTED;
        } else if (pct > 8U) {
            bcol = OGND_COL_MUTED;
        }
        int bx = start_x + (int)i * 6;
        opengnd_lcd_hil_fill_rect(bx, baseline_y - bh, 4, bh, bcol);

        /* Falling neon peak-hold cap */
        if (active_orange && s_peak_hold[i] > 10U) {
            int ph = (s_peak_hold[i] * max_bar_h) / 100;
            if (ph > max_bar_h) ph = max_bar_h;
            int py = baseline_y - ph - 2;
            if (py >= y + 4) {
                opengnd_lcd_hil_fill_rect(bx, py, 4, 2,
                                          (s_peak_hold[i] >= 80U) ? OGND_COL_TEXT : OGND_COL_ORANGE);
            }
        }
    }
    opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, x + w - 74, y + 3, 68, OGND_COL_MUTED, "FX:SPEC");
}

static void draw_fx_cassette(uint16_t *fb, int x, int y, int w, int h,
                             const rec_audio_status_t *ast, bool recording)
{
    draw_rounded_card(fb, x, y, w, h, 8, OGND_COL_SURFACE,
                      recording ? OGND_COL_ORANGE : OGND_COL_BORDER);
    /* Inner dark cassette window */
    draw_rounded_card(fb, x + 16, y + 7, w - 32, h - 18, 6, OGND_COL_BG, OGND_COL_BORDER);

    if (recording) {
        s_reel_angle = (uint16_t)((s_reel_angle + 18U) % 360U);
    }

    static const int8_t cos_lut[12] = {100, 87, 50, 0, -50, -87, -100, -87, -50, 0, 50, 87};
    static const int8_t sin_lut[12] = {0, 50, 87, 100, 87, 50, 0, -50, -87, -100, -87, -50};

    const int reel_x[2] = {x + 86, x + w - 86};
    const int reel_y = y + 27;
    const int r_out = 16;
    const int r_in = 5;

    /* Tape bridge between the two reels */
    opengnd_lcd_hil_fill_rect(reel_x[0] + r_out - 2, reel_y - 4, (reel_x[1] - reel_x[0]) - 2 * r_out + 4, 8, OGND_COL_ELEVATED);
    for (int ri = 0; ri < 2; ++ri) {
        int cx = reel_x[ri];
        draw_circle_outline(fb, cx, reel_y, r_out, recording ? OGND_COL_ORANGE : OGND_COL_MUTED);
        draw_circle_outline(fb, cx, reel_y, r_in, OGND_COL_TEXT);
        int base_idx = (int)((s_reel_angle / 30U) % 12U);
        for (int sp = 0; sp < 3; ++sp) {
            int idx = (base_idx + sp * 4) % 12;
            int dx = (cos_lut[idx] * (r_out - 2)) / 100;
            int dy = (sin_lut[idx] * (r_out - 2)) / 100;
            draw_line_2d(fb, cx - dx, reel_y - dy, cx + dx, reel_y + dy,
                         recording ? OGND_COL_AMBER : OGND_COL_BORDER);
        }
    }

    /* Bottom slim live level meter bar inside cassette */
    int bar_w = w - 44;
    int fill_w = (ast->rec_level_pct * bar_w) / 100;
    opengnd_lcd_hil_fill_rect(x + 22, y + h - 8, bar_w, 4, OGND_COL_ELEVATED);
    if (fill_w > 0) {
        opengnd_lcd_hil_fill_rect(x + 22, y + h - 8, fill_w, 4,
                                  (ast->rec_level_pct > 80U) ? OGND_COL_RED : OGND_COL_ORANGE);
    }
    opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, x + w - 74, y + 3, 68, OGND_COL_MUTED, "FX:TAPE");
}

static void draw_fx_asr_live(uint16_t *fb, ognd_lang_t lang, int x, int y, int w, int h,
                             const rec_audio_status_t *ast, bool recording)
{
    rec_asr_live_t asr;
    recorder_asr_get_live(&asr);

    bool active_ok = (asr.state == REC_ASR_STATE_ACTIVE_LAN || asr.state == REC_ASR_STATE_ACTIVE_CLOUD);
    uint16_t bd = active_ok ? OGND_COL_GREEN : (recording ? OGND_COL_ORANGE : OGND_COL_BORDER);
    draw_rounded_card(fb, x, y, w, h, 8, OGND_COL_SURFACE, bd);

    /* Mini header inside ASR card: 16-bar compact waveform + ASR source pill */
    for (int i = 0; i < 16; ++i) {
        uint8_t v = ast->vu_bars[(i * 3) % REC_VU_BAR_COUNT];
        int bh = (v * 10) / 100;
        if (bh < 2) bh = 2;
        opengnd_lcd_hil_fill_rect(x + 8 + i * 5, y + 14 - bh, 3, bh,
                                  recording ? OGND_COL_ORANGE : OGND_COL_MUTED);
    }
    const char *src_lbl = "ASR:OFF";
    uint16_t src_col = OGND_COL_MUTED;
    if (!asr.enabled || !asr.configured) {
        src_lbl = "ASR:UNSET";
    } else if (asr.state == REC_ASR_STATE_ACTIVE_LAN || asr.state == REC_ASR_STATE_SENDING_LAN) {
        src_lbl = "ASR:LAN";
        src_col = OGND_COL_GREEN;
    } else if (asr.state == REC_ASR_STATE_ACTIVE_CLOUD || asr.state == REC_ASR_STATE_SENDING_CLOUD) {
        src_lbl = "ASR:CLOUD";
        src_col = OGND_COL_ORANGE;
    } else if (asr.state == REC_ASR_STATE_OFFLINE) {
        src_lbl = "ASR:OFFLINE";
        src_col = OGND_COL_AMBER;
    } else {
        src_lbl = "ASR:READY";
        src_col = OGND_COL_GREEN;
    }
    opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, x + 98, y + 4, 120, src_col, src_lbl);
    opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, x + w - 68, y + 4, 62, OGND_COL_MUTED, "FX:ASR");

    /* Live scrolling 2-line 16px UTF-8 subtitle area */
    if (asr.line_count > 0U) {
        uint8_t start = (asr.line_count > 2U) ? (uint8_t)(asr.line_count - 2U) : 0U;
        for (uint8_t r = 0U; r < 2U && (start + r) < asr.line_count; ++r) {
            bool newest = ((start + r + 1U) == asr.line_count);
            opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, x + 8, y + 18 + (int)r * 18, w - 16,
                                   newest ? OGND_COL_TEXT : OGND_COL_MUTED, asr.lines[start + r]);
        }
    } else if (!asr.configured) {
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, x + 8, y + 24, w - 16, OGND_COL_MUTED,
                               ognd_i18n_pick(lang,
                                              "Set LAN/BYOK ASR in Desktop",
                                              "请在桌面端配置本地/云端 ASR",
                                              "請在桌面端設定本機/雲端 ASR"));
    } else {
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, x + 8, y + 24, w - 16, OGND_COL_MUTED,
                               recording
                                   ? ognd_i18n_pick(lang, "Listening for live speech...", "正在动态回采语音字幕...", "正在動態回採語音字幕...")
                                   : ognd_i18n_pick(lang, "Ready · Start REC for Live ASR", "已就绪 · 开始录音即实时出字幕", "已就緒 · 開始錄音即即時出字幕"));
    }
}

static void draw_vu_bars(uint16_t *fb, ognd_lang_t lang, int x, int y, int w, int h,
                         const rec_audio_status_t *ast, bool active_orange)
{
    if (s_vis_mode == REC_VIS_CASSETTE) {
        draw_fx_cassette(fb, x, y, w, h, ast, active_orange);
    } else if (s_vis_mode == REC_VIS_ASR_LIVE) {
        draw_fx_asr_live(fb, lang, x, y, w, h, ast, active_orange);
    } else {
        draw_fx_spectrum(fb, x, y, w, h, ast->vu_bars, active_orange);
    }
}

static void render_home_view(uint16_t *fb,
                             ognd_lang_t lang,
                             const rec_storage_status_t *st,
                             const rec_audio_status_t *ast,
                             const rec_file_info_t *files,
                             size_t file_cnt)
{
    int64_t now_us = esp_timer_get_time();
    bool has_toast = (s_toast[0] != '\0' && now_us < s_toast_until_us);

    /* Status / Mode Pill (y=32..52) */
    if (s_low_bat_protect) {
        draw_rounded_card(fb, 10, 32, 300, 20, 6, OGND_COL_DARK_RED, OGND_COL_RED);
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 18, 34, 284, OGND_COL_RED,
                               ognd_i18n_pick(lang,
                                              "Low Battery (<3.32V) · Saved",
                                              "低电量保护 (<3.32V) · 已提前安全存盘",
                                              "低電量保護 (<3.32V) · 已提前安全存檔"));
    } else if (st->recording) {
        char rec_hdr[96];
        const char *tier_lbl = (st->tier == REC_STORAGE_SDCARD)
                                   ? "TF ADPCM"
                                   : ognd_i18n_pick(lang, "Flash ADPCM", "ADPCM 闪念", "ADPCM 快閃");
        snprintf(rec_hdr, sizeof(rec_hdr),
                 ognd_i18n_pick(lang, "REC · %.32s (%s)", "录音中 · %.32s (%s)", "錄音中 · %.32s (%s)"),
                 st->active_file, tier_lbl);
        draw_rounded_card(fb, 10, 32, 300, 20, 6, OGND_COL_DARK_ORANGE, OGND_COL_ORANGE);
        bool blink = (((now_us / 400000LL) & 1LL) == 0LL);
        fill_rounded_rect(fb, 18, 38, 8, 8, 4, blink ? OGND_COL_RED : OGND_COL_ORANGE);
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 32, 34, 270, OGND_COL_TEXT, rec_hdr);
    } else if (has_toast) {
        draw_rounded_card(fb, 10, 32, 300, 20, 6, OGND_COL_DARK_GREEN, OGND_COL_GREEN);
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 18, 34, 284, OGND_COL_GREEN, s_toast);
    } else {
        draw_rounded_card(fb, 10, 32, 300, 20, 6, OGND_COL_SURFACE, OGND_COL_BORDER);
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 18, 34, 284, OGND_COL_MUTED,
                               ognd_i18n_pick(lang,
                                              "PocketNote v2.0 · Tap FX Card / REC",
                                              "PocketNote v2.0 · 点动效区切换 · 按旋钮录",
                                              "PocketNote v2.0 · 點動效區切換 · 按旋鈕錄"));
    }

    /* Central Large Monospace HH:MM:SS Timer (y=56..86) */
    char timer_str[16];
    fmt_hhmmss(st->recording ? st->active_sec : 0U, timer_str, sizeof(timer_str));
    uint16_t timer_col = st->recording ? OGND_COL_ORANGE : OGND_COL_TEXT;
    {
        int tw = opengnd_utf8_measure_width_28px(timer_str);
        int tx = (OGND_LCD_W - tw) / 2;
        if (tx < 8) tx = 8;
        opengnd_utf8_draw_line_28px(fb, OGND_LCD_W, OGND_LCD_H, tx, 57, 304, timer_col, timer_str);
    }

    /* Bookmark & Capacity Strip (y=88..106) */
    if (st->recording) {
        char bm_str[64];
        if (st->tier == REC_STORAGE_FLASH) {
            uint32_t rem_sec = (st->free_kb > 20U) ? (((st->free_kb - 20U) * 1024U) / 8111U) : 0U;
            snprintf(bm_str, sizeof(bm_str),
                     ognd_i18n_pick(lang,
                                    "%u Marks · Flash %lus left",
                                    "已打 %u 处标记 · 闪念余 %lus",
                                    "已打 %u 處標記 · 空間餘 %lus"),
                     (unsigned)st->active_bookmarks_count, (unsigned long)rem_sec);
        } else {
            snprintf(bm_str, sizeof(bm_str),
                     ognd_i18n_pick(lang,
                                    "%u Marks · Press SW3 to Mark",
                                    "已打 %u 处标记 · 按 SW3 打重点",
                                    "已打 %u 處標記 · 按 SW3 打重點"),
                     (unsigned)st->active_bookmarks_count);
        }
        int bw = opengnd_utf8_measure_width(bm_str);
        int bx = (OGND_LCD_W - (bw + 14)) / 2;
        if (bx < 10) bx = 10;
        draw_flag_icon(bx, 90, OGND_COL_TEXT, OGND_COL_ORANGE);
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, bx + 14, 88, 290,
                               (st->active_bookmarks_count > 0U) ? OGND_COL_ORANGE : OGND_COL_MUTED,
                               bm_str);
    } else {
        char idle_sub[128];
        if (st->tier == REC_STORAGE_FLASH) {
            uint32_t rem_sec = (st->free_kb > 20U) ? (((st->free_kb - 20U) * 1024U) / 8111U) : 0U;
            snprintf(idle_sub, sizeof(idle_sub),
                     ognd_i18n_pick(lang,
                                    "Flash · %lu KB (~%lus) · Auto Roll",
                                    "闪念模式 · 可用 %lu KB (~%lus) · 满自动滚动",
                                    "快閃模式 · 可用 %lu KB (~%lus) · 滿自動循環"),
                     (unsigned long)st->free_kb, (unsigned long)rem_sec);
        } else if (file_cnt > 0U) {
            char dstr[12];
            fmt_mmss(files[0].duration_sec, dstr, sizeof(dstr));
            snprintf(idle_sub, sizeof(idle_sub),
                     ognd_i18n_pick(lang,
                                    "Latest: %.28s (%s) · %u clips",
                                    "最新: %.32s (%s) · 共 %u 条录音",
                                    "最新: %.32s (%s) · 共 %u 筆錄音"),
                     files[0].name, dstr, (unsigned)file_cnt);
        } else {
            snprintf(idle_sub, sizeof(idle_sub), "%s",
                     ognd_i18n_pick(lang,
                                    "Ready · 16kHz Mic · Local Storage",
                                    "已就绪 · 16kHz 降噪拾音 · 免月费本地存储",
                                    "已就緒 · 16kHz 降噪收音 · 免月費本機儲存"));
        }
        int iw = opengnd_utf8_measure_width(idle_sub);
        int ix = (OGND_LCD_W - iw) / 2;
        if (ix < 10) ix = 10;
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, ix, 88, 300, OGND_COL_MUTED, idle_sub);
    }

    /* Central Interactive Visual FX Card (y=108..164): Spectrum / Tape Deck / ASR Live */
    draw_vu_bars(fb, lang, 10, 108, 300, 56, ast, st->recording);

    /* Sub-hint strip (y=168..186) */
    char foot_hint[128];
    if (st->recording) {
        snprintf(foot_hint, sizeof(foot_hint), "%s",
                 ognd_i18n_pick(lang,
                                "Knob / Tap FX: Spectrum · Tape · Live ASR",
                                "旋转/点动效区切换: 频谱 · 磁带 · 动态回采",
                                "旋轉/點動效區切換: 頻譜 · 磁帶 · 動態回採"));
    } else if (s_wifi_active) {
        if (s_wifi_is_ap) {
            snprintf(foot_hint, sizeof(foot_hint),
                     ognd_i18n_pick(lang,
                                    "AP %.32s -> http://192.168.4.1/",
                                    "热点 %.32s -> http://192.168.4.1/",
                                    "熱點 %.32s -> http://192.168.4.1/"),
                     s_wifi_ssid);
        } else {
            snprintf(foot_hint, sizeof(foot_hint), "http://opengnd-recorder.local (%.32s)", s_wifi_ip);
        }
    } else {
        snprintf(foot_hint, sizeof(foot_hint), "%s",
                 ognd_i18n_pick(lang,
                                "OFFLINE · Tap [Wi-Fi Sync] or Plug USB",
                                "OFFLINE 省电中 · 点右下 [Wi-Fi同步] 或插USB导出",
                                "OFFLINE 省電中 · 點右下 [Wi-Fi同步] 或插USB匯出"));
    }
    int hw = opengnd_utf8_measure_width(foot_hint);
    int hx = (OGND_LCD_W - hw) / 2;
    if (hx < 8) hx = 8;
    opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, hx, 168, 304,
                           s_wifi_active && !st->recording ? OGND_COL_GREEN : OGND_COL_MUTED,
                           foot_hint);

    /* Bottom Action Bar (y=190..232) */
    if (st->recording) {
        draw_centered_utf8_btn(fb, 8, 190, 148, 42,
                               OGND_COL_DARK_RED, OGND_COL_RED, OGND_COL_RED,
                               ognd_i18n_pick(lang, "Stop & Save", "■ 停止并保存", "■ 停止並儲存"));
        draw_centered_utf8_btn(fb, 164, 190, 148, 42,
                               OGND_COL_DARK_ORANGE, OGND_COL_ORANGE, OGND_COL_ORANGE,
                               ognd_i18n_pick(lang, "Bookmark", "打重点标记", "打重點標記"));
        draw_flag_icon(176, 205, OGND_COL_TEXT, OGND_COL_ORANGE);
    } else {
        draw_centered_utf8_btn(fb, 8, 190, 104, 42,
                               OGND_COL_ORANGE, OGND_COL_ORANGE, OGND_COL_BG,
                               ognd_i18n_pick(lang, "REC", "● 开始录音", "● 開始錄音"));
        char list_lbl[24];
        snprintf(list_lbl, sizeof(list_lbl),
                 ognd_i18n_pick(lang, "Files(%u)", "列表(%u)", "列表(%u)"),
                 (unsigned)file_cnt);
        draw_centered_utf8_btn(fb, 118, 190, 92, 42,
                               OGND_COL_SURFACE, OGND_COL_BORDER, OGND_COL_TEXT,
                               list_lbl);
        draw_centered_utf8_btn(fb, 216, 190, 96, 42,
                               s_wifi_active ? OGND_COL_DARK_GREEN : OGND_COL_SURFACE,
                               s_wifi_active ? OGND_COL_GREEN : OGND_COL_BORDER,
                               s_wifi_active ? OGND_COL_GREEN : OGND_COL_TEXT,
                               s_wifi_active ? ognd_i18n_pick(lang, "Wi-Fi On", "Wi-Fi 已开", "Wi-Fi 已開")
                                             : ognd_i18n_pick(lang, "Wi-Fi Sync", "Wi-Fi 同步", "Wi-Fi 同步"));
    }
}

static void render_list_or_player_view(uint16_t *fb,
                                       ognd_lang_t lang,
                                       const rec_audio_status_t *ast,
                                       const rec_file_info_t *files,
                                       size_t file_cnt)
{
    int64_t now_us = esp_timer_get_time();

    if (ast->playing) {
        rec_file_info_t meta;
        memset(&meta, 0, sizeof(meta));
        (void)recorder_storage_find_file(ast->play_file, &meta);

        char cur_str[12], tot_str[12], hdr_str[96];
        fmt_mmss(ast->play_pos_sec, cur_str, sizeof(cur_str));
        fmt_mmss(ast->play_total_sec, tot_str, sizeof(tot_str));
        snprintf(hdr_str, sizeof(hdr_str), "%s · %.47s",
                 ast->play_paused
                     ? ognd_i18n_pick(lang, "Paused", "已暂停", "已暫停")
                     : ognd_i18n_pick(lang, "Playing", "扬声器回放中", "揚聲器回放中"),
                 ast->play_file);

        draw_rounded_card(fb, 10, 32, 300, 20, 6, OGND_COL_DARK_ORANGE, OGND_COL_ORANGE);
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 18, 34, 284, OGND_COL_ORANGE, hdr_str);

        /* Playback card (y=56..146) */
        draw_rounded_card(fb, 10, 56, 300, 90, 8, OGND_COL_SURFACE, OGND_COL_BORDER);
        char tm_line[32];
        snprintf(tm_line, sizeof(tm_line), "%s / %s", cur_str, tot_str);
        {
            int tw = opengnd_utf8_measure_width_28px(tm_line);
            int tx = 10 + (300 - tw) / 2;
            if (tx < 16) tx = 16;
            opengnd_utf8_draw_line_28px(fb, OGND_LCD_W, OGND_LCD_H, tx, 63, 288, OGND_COL_TEXT, tm_line);
        }

        /* Interactive timeline with Bookmark ticks (x=20, y=100, w=280, h=12) */
        fill_rounded_rect(fb, 20, 102, 280, 8, 4, OGND_COL_ELEVATED);
        uint32_t tot = (ast->play_total_sec > 0U) ? ast->play_total_sec : 1U;
        uint32_t pos = (ast->play_pos_sec <= tot) ? ast->play_pos_sec : tot;
        int prog_w = (int)((280ULL * pos) / tot);
        if (prog_w > 0) {
            fill_rounded_rect(fb, 20, 102, prog_w, 8, 4, OGND_COL_ORANGE);
        }
        /* Bookmark markers along progress bar */
        for (uint8_t b = 0U; b < meta.bookmark_count; ++b) {
            uint32_t bs = meta.bookmarks_sec[b];
            if (bs > tot) bs = tot;
            int bx = 20 + (int)((276ULL * bs) / tot);
            opengnd_lcd_hil_fill_rect(bx, 97, 3, 18, OGND_COL_GREEN);
        }

        /* Compact 48-bar playback VU strip (y=120..140) */
        int start_x = 16;
        for (size_t i = 0U; i < REC_VU_BAR_COUNT; ++i) {
            int bh = (ast->vu_bars[i] * 16) / 100;
            if (bh < 2) bh = 2;
            opengnd_lcd_hil_fill_rect(start_x + (int)i * 6, 138 - bh, 4, bh,
                                      ast->play_paused ? OGND_COL_MUTED : OGND_COL_ORANGE);
        }

        /* Info row (y=152..182) */
        char bm_hint[72];
        if (meta.bookmark_count > 0U) {
            snprintf(bm_hint, sizeof(bm_hint),
                     ognd_i18n_pick(lang,
                                    "%u Marks (green) · Knob +-5s",
                                    "共 %u 处重点标记 (绿线) · 旋转快进退 ±5s",
                                    "共 %u 處重點標記 (綠線) · 旋轉快轉倒帶 ±5s"),
                     (unsigned)meta.bookmark_count);
        } else {
            snprintf(bm_hint, sizeof(bm_hint), "%s",
                     ognd_i18n_pick(lang,
                                    "No Marks · Knob +-5s · Tap Bar",
                                    "无重点标记 · 旋转旋钮快进退 ±5s · 点进度条跳转",
                                    "無重點標記 · 旋轉旋鈕快轉 ±5s · 點進度條跳轉"));
        }
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 16, 156, 288, OGND_COL_MUTED, bm_hint);

        /* Bottom playback bar */
        draw_centered_utf8_btn(fb, 8, 190, 94, 42,
                               OGND_COL_SURFACE, OGND_COL_BORDER, OGND_COL_TEXT,
                               ast->play_paused
                                   ? ognd_i18n_pick(lang, "Resume", "继续", "繼續")
                                   : ognd_i18n_pick(lang, "Pause", "暂停", "暫停"));
        draw_centered_utf8_btn(fb, 108, 190, 118, 42,
                               (meta.bookmark_count > 0U) ? OGND_COL_DARK_ORANGE : OGND_COL_SURFACE,
                               (meta.bookmark_count > 0U) ? OGND_COL_ORANGE : OGND_COL_BORDER,
                               (meta.bookmark_count > 0U) ? OGND_COL_ORANGE : OGND_COL_MUTED,
                               ognd_i18n_pick(lang, "Next Mark", "下一标记", "下一標記"));
        draw_centered_utf8_btn(fb, 232, 190, 80, 42,
                               OGND_COL_DARK_RED, OGND_COL_RED, OGND_COL_RED,
                               ognd_i18n_pick(lang, "Stop", "停止", "停止"));
        return;
    }

    /* File Browser View */
    if (s_list_idx < 0) s_list_idx = 0;
    if (file_cnt > 0U && s_list_idx >= (int)file_cnt) {
        s_list_idx = (int)file_cnt - 1;
    }
    if (s_list_idx < s_list_scroll) {
        s_list_scroll = s_list_idx;
    }
    if (s_list_idx >= s_list_scroll + 4) {
        s_list_scroll = s_list_idx - 3;
    }
    if (s_list_scroll < 0) s_list_scroll = 0;

    char hdr[64];
    snprintf(hdr, sizeof(hdr),
             ognd_i18n_pick(lang,
                            "Recordings (%u) · Knob/Tap Play",
                            "历史录音 (%u) · 旋转切换 · 点击或按旋钮播放",
                            "歷史錄音 (%u) · 旋轉切換 · 點擊或按旋鈕播放"),
             (unsigned)file_cnt);
    opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 10, 33, 300, OGND_COL_MUTED, hdr);

    if (file_cnt == 0U) {
        draw_rounded_card(fb, 12, 58, 296, 118, 8, OGND_COL_SURFACE, OGND_COL_BORDER);
        opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, 52, 106, 224, OGND_COL_MUTED,
                               ognd_i18n_pick(lang,
                                              "Empty · Press Back to Record",
                                              "暂无录音 · 按 [返回] 开始录制",
                                              "暫無錄音 · 按 [返回] 開始錄製"));
    } else {
        for (int row = 0; row < 4; ++row) {
            int idx = s_list_scroll + row;
            if (idx >= (int)file_cnt) break;
            const rec_file_info_t *f = &files[idx];
            int ry = 54 + row * 32;
            bool sel = (idx == s_list_idx);
            draw_rounded_card(fb, 8, ry, 304, 29, 6,
                              sel ? OGND_COL_DARK_ORANGE : OGND_COL_SURFACE,
                              sel ? OGND_COL_ORANGE : OGND_COL_BORDER);
            if (sel) {
                opengnd_lcd_hil_fill_rect(8, ry + 3, 3, 23, OGND_COL_ORANGE);
            }

            char dstr[12], sstr[16], line[48];
            fmt_mmss(f->duration_sec, dstr, sizeof(dstr));
            fmt_size_human(f->size_bytes, sstr, sizeof(sstr));
            opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 16, ry + 8, 102,
                                        OGND_COL_TEXT, f->name);

            /* Format / Transcript badge */
            if (f->has_transcript) {
                opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 122, ry + 8, 34, OGND_COL_GREEN, "TXT");
            } else {
                uint16_t fcol = (f->format == REC_FMT_WAV) ? OGND_COL_GREEN : OGND_COL_AMBER;
                opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 122, ry + 8, 34, fcol,
                                            (f->format == REC_FMT_WAV) ? "WAV" : "OGND");
            }

            /* Duration + Size */
            snprintf(line, sizeof(line), "%s %s", dstr, sstr);
            opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 158, ry + 8, 114,
                                        OGND_COL_MUTED, line);

            /* Bookmark badge */
            if (f->bookmark_count > 0U) {
                char bm_b[8];
                snprintf(bm_b, sizeof(bm_b), "%u", (unsigned)f->bookmark_count);
                draw_flag_icon(276, ry + 8, OGND_COL_TEXT, OGND_COL_ORANGE);
                opengnd_utf8_draw_line_12px(fb, OGND_LCD_W, OGND_LCD_H, 288, ry + 8, 22,
                                            OGND_COL_ORANGE, bm_b);
            }
        }
    }

    bool del_armed = (s_delete_arm_idx == s_list_idx && now_us < s_delete_arm_until_us && file_cnt > 0U);
    draw_centered_utf8_btn(fb, 8, 190, 96, 42,
                           (file_cnt > 0U) ? OGND_COL_ORANGE : OGND_COL_SURFACE,
                           (file_cnt > 0U) ? OGND_COL_ORANGE : OGND_COL_BORDER,
                           (file_cnt > 0U) ? OGND_COL_BG : OGND_COL_MUTED,
                           ognd_i18n_pick(lang, "Play", "播放", "播放"));
    draw_centered_utf8_btn(fb, 110, 190, 66, 42,
                           del_armed ? OGND_COL_RED : OGND_COL_DARK_RED,
                           OGND_COL_RED,
                           del_armed ? OGND_COL_BG : OGND_COL_RED,
                           del_armed ? ognd_i18n_pick(lang, "Sure?", "确认?", "確認?")
                                     : ognd_i18n_pick(lang, "Del", "删除", "刪除"));
    draw_centered_utf8_btn(fb, 182, 190, 66, 42,
                           s_wifi_active ? OGND_COL_DARK_GREEN : OGND_COL_SURFACE,
                           s_wifi_active ? OGND_COL_GREEN : OGND_COL_BORDER,
                           s_wifi_active ? OGND_COL_GREEN : OGND_COL_TEXT,
                           "Wi-Fi");
    draw_centered_utf8_btn(fb, 254, 190, 58, 42,
                           OGND_COL_SURFACE, OGND_COL_BORDER, OGND_COL_TEXT,
                           ognd_i18n_pick(lang, "Back", "返回", "返回"));
}

/* -------------------------------------------------------------------------
 * Touch Hit-Testing & Physical Button Handlers
 * ------------------------------------------------------------------------- */
static touch_zone_t hit_test(int x, int y, const rec_storage_status_t *st, const rec_audio_status_t *ast)
{
    if (y >= 0 && y <= 28 && x >= 140 && x <= 260) {
        return TZ_WIFI_PILL;
    }

    if (s_view == UI_VIEW_HOME) {
        if (y >= 106 && y <= 168 && x >= 8 && x <= 312) {
            return TZ_FX_CARD;
        }
        if (y >= 188 && y <= 238) {
            if (st->recording) {
                if (x >= 6 && x <= 158) return TZ_REC_STOP_BTN;
                if (x >= 160 && x <= 314) return TZ_BOOKMARK_BTN;
            } else {
                if (x >= 6 && x <= 114) return TZ_HOME_REC_BTN;
                if (x >= 116 && x <= 212) return TZ_HOME_LIST_BTN;
                if (x >= 214 && x <= 314) return TZ_HOME_WIFI_BTN;
            }
        }
        return TZ_NONE;
    }

    /* UI_VIEW_LIST */
    if (ast->playing) {
        if (y >= 88 && y <= 122 && x >= 16 && x <= 304) {
            return TZ_PLAY_SCRUB_BAR;
        }
        if (y >= 188 && y <= 238) {
            if (x >= 6 && x <= 104) return TZ_PLAY_PAUSE_BTN;
            if (x >= 106 && x <= 228) return TZ_PLAY_NEXT_BM_BTN;
            if (x >= 230 && x <= 314) return TZ_PLAY_STOP_BTN;
        }
        return TZ_NONE;
    }

    if (y >= 52 && y <= 182) {
        int row = (y - 52) / 32;
        if (row >= 0 && row < 4) {
            return (touch_zone_t)(TZ_LIST_ROW_0 + row);
        }
    }
    if (y >= 188 && y <= 238) {
        if (x >= 6 && x <= 106) return TZ_LIST_PLAY_BTN;
        if (x >= 108 && x <= 178) return TZ_LIST_DEL_BTN;
        if (x >= 180 && x <= 250) return TZ_LIST_WIFI_BTN;
        if (x >= 252 && x <= 314) return TZ_LIST_BACK_BTN;
    }
    return TZ_NONE;
}

static void execute_touch_zone(touch_zone_t z, int tx)
{
    rec_storage_status_t st;
    rec_audio_status_t ast;
    recorder_storage_get_status(&st);
    recorder_audio_get_status(&ast);

    switch (z) {
        case TZ_WIFI_PILL:
        case TZ_HOME_WIFI_BTN:
        case TZ_LIST_WIFI_BTN:
            if (!st.recording && s_act.on_toggle_wifi) {
                s_act.on_toggle_wifi();
            }
            break;
        case TZ_FX_CARD:
            recorder_ui_cycle_visual_mode(1);
            break;
        case TZ_REC_STOP_BTN:
        case TZ_HOME_REC_BTN:
            if (s_act.on_toggle_record) {
                s_act.on_toggle_record();
            }
            break;
        case TZ_BOOKMARK_BTN:
            if (st.recording && s_act.on_add_bookmark) {
                s_act.on_add_bookmark();
            }
            break;
        case TZ_HOME_LIST_BTN:
            s_view = UI_VIEW_LIST;
            s_list_idx = 0;
            s_list_scroll = 0;
            s_delete_arm_idx = -1;
            s_dirty = true;
            break;
        case TZ_LIST_BACK_BTN:
            s_view = UI_VIEW_HOME;
            s_delete_arm_idx = -1;
            s_dirty = true;
            break;
        case TZ_LIST_ROW_0:
        case TZ_LIST_ROW_1:
        case TZ_LIST_ROW_2:
        case TZ_LIST_ROW_3: {
            int row = (int)(z - TZ_LIST_ROW_0);
            int target_idx = s_list_scroll + row;
            rec_file_info_t files[REC_MAX_FILES];
            size_t cnt = recorder_storage_copy_file_list(files, REC_MAX_FILES);
            if (target_idx >= 0 && target_idx < (int)cnt) {
                if (s_list_idx == target_idx && s_act.on_start_playback) {
                    s_act.on_start_playback(files[target_idx].name);
                } else {
                    s_list_idx = target_idx;
                    s_delete_arm_idx = -1;
                }
                s_dirty = true;
            }
            break;
        }
        case TZ_LIST_PLAY_BTN: {
            rec_file_info_t files[REC_MAX_FILES];
            size_t cnt = recorder_storage_copy_file_list(files, REC_MAX_FILES);
            if (cnt > 0U && s_list_idx >= 0 && s_list_idx < (int)cnt && s_act.on_start_playback) {
                s_act.on_start_playback(files[s_list_idx].name);
            }
            break;
        }
        case TZ_LIST_DEL_BTN: {
            rec_file_info_t files[REC_MAX_FILES];
            size_t cnt = recorder_storage_copy_file_list(files, REC_MAX_FILES);
            if (cnt == 0U || s_list_idx < 0 || s_list_idx >= (int)cnt) break;
            int64_t now_us = esp_timer_get_time();
            if (s_delete_arm_idx == s_list_idx && now_us < s_delete_arm_until_us) {
                s_delete_arm_idx = -1;
                if (s_act.on_delete_file) {
                    s_act.on_delete_file(files[s_list_idx].name);
                }
            } else {
                s_delete_arm_idx = s_list_idx;
                s_delete_arm_until_us = now_us + 4000000LL;
            }
            s_dirty = true;
            break;
        }
        case TZ_PLAY_SCRUB_BAR:
            if (ast.playing && ast.play_total_sec > 0U && s_act.on_seek_abs) {
                int rel = tx - 20;
                if (rel < 0) rel = 0;
                if (rel > 280) rel = 280;
                uint32_t target = (uint32_t)(((uint64_t)rel * ast.play_total_sec) / 280ULL);
                s_act.on_seek_abs(target);
            }
            break;
        case TZ_PLAY_PAUSE_BTN:
            if (s_act.on_toggle_pause) {
                s_act.on_toggle_pause();
            }
            break;
        case TZ_PLAY_NEXT_BM_BTN:
            if (s_act.on_jump_next_bookmark) {
                s_act.on_jump_next_bookmark();
            }
            break;
        case TZ_PLAY_STOP_BTN:
            if (s_act.on_stop_playback) {
                s_act.on_stop_playback();
            }
            break;
        default:
            break;
    }
}

/* -------------------------------------------------------------------------
 * Public UI Lifecycle & Event Dispatch
 * ------------------------------------------------------------------------- */
void recorder_ui_init(void)
{
    const ledc_timer_config_t bl_timer = {
        .speed_mode = BL_LEDC_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = BL_LEDC_TIMER,
        .freq_hz = BOARD_LCD_BL_PWM_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t bl_ch = {
        .gpio_num = BOARD_LCD_PIN_BL,
        .speed_mode = BL_LEDC_MODE,
        .channel = BL_LEDC_CHANNEL,
        .timer_sel = BL_LEDC_TIMER,
        .duty = BL_LEDC_DUTY_MAX,
        .hpoint = 0,
    };
    if (ledc_timer_config(&bl_timer) == ESP_OK && ledc_channel_config(&bl_ch) == ESP_OK) {
        s_ledc_ready = true;
        set_backlight_duty(BL_LEDC_DUTY_MAX);
    }
    s_ui_lang = ognd_i18n_load_nvs();
    s_screen_dimmed = false;
    s_last_activity_us = esp_timer_get_time();
    s_dirty = true;
}

void recorder_ui_set_lang(ognd_lang_t lang)
{
    if (lang != OGND_LANG_ZH_CN && lang != OGND_LANG_ZH_TW) {
        lang = OGND_LANG_EN;
    }
    if (s_ui_lang != lang) {
        s_ui_lang = lang;
        s_toast[0] = '\0';
        s_dirty = true;
    }
}

ognd_lang_t recorder_ui_get_lang(void)
{
    return s_ui_lang;
}

void recorder_ui_set_actions(const rec_ui_actions_t *actions)
{
    if (actions) {
        s_act = *actions;
    }
}

void recorder_ui_set_network_info(bool wifi_active, const char *ip, const char *ssid, bool is_ap)
{
    bool changed = (s_wifi_active != wifi_active) || (s_wifi_is_ap != is_ap);
    s_wifi_active = wifi_active;
    s_wifi_is_ap = is_ap;
    if (ip) {
        if (strcmp(s_wifi_ip, ip) != 0) changed = true;
        snprintf(s_wifi_ip, sizeof(s_wifi_ip), "%s", ip);
    }
    if (ssid) {
        snprintf(s_wifi_ssid, sizeof(s_wifi_ssid), "%s", ssid);
    }
    if (changed) s_dirty = true;
}

void recorder_ui_set_battery_info(int vbat_mv, int pct, bool charging, bool low_bat_protect)
{
    bool changed = (s_bat_pct != pct) || (s_bat_chg != charging) || (s_low_bat_protect != low_bat_protect);
    s_bat_mv = vbat_mv;
    s_bat_pct = pct;
    s_bat_chg = charging;
    s_low_bat_protect = low_bat_protect;
    if (changed) s_dirty = true;
}

void recorder_ui_show_toast(const char *msg, uint32_t duration_ms)
{
    if (!msg) return;
    snprintf(s_toast, sizeof(s_toast), "%s", msg);
    s_toast_until_us = esp_timer_get_time() + (int64_t)duration_ms * 1000LL;
    s_dirty = true;
}

void recorder_ui_mark_dirty(void)
{
    s_dirty = true;
}

bool recorder_ui_take_dirty(void)
{
    bool d = s_dirty;
    s_dirty = false;
    return d;
}

void recorder_ui_open_list(bool open)
{
    ui_view_t nxt = open ? UI_VIEW_LIST : UI_VIEW_HOME;
    if (s_view != nxt) {
        s_view = nxt;
        s_delete_arm_idx = -1;
        s_dirty = true;
    }
}

void recorder_ui_tick_20ms(bool allow_touch)
{
    int64_t now_us = esp_timer_get_time();
    rec_storage_status_t st;
    rec_audio_status_t ast;
    recorder_storage_get_status(&st);
    recorder_audio_get_status(&ast);

    /* Backlight power-saving rule: dim to 15% after 15s idle ONLY while recording */
    if (st.recording && !opengnd_fw_switcher_is_open()) {
        if (!s_screen_dimmed && (now_us - s_last_activity_us) >= BL_DIM_IDLE_US) {
            s_screen_dimmed = true;
            set_backlight_duty(BL_DIM_DUTY);
        }
    } else if (s_screen_dimmed) {
        s_screen_dimmed = false;
        set_backlight_duty(BL_LEDC_DUTY_MAX);
    }

    if (!allow_touch || !recorder_touch_is_ready()) {
        return;
    }

    int tx = 0, ty = 0;
    bool down = false;
    (void)recorder_touch_poll(&tx, &ty, &down);

    if (down) {
        s_release_streak = 0U;
        if (!s_touch_was_down) {
            s_touch_was_down = true;
            if (s_screen_dimmed) {
                /* Touch-to-wake: light up immediately without risking an accidental Stop tap */
                recorder_ui_wake_backlight();
                s_wake_consumed_touch = true;
                s_pressed_zone = TZ_NONE;
            } else {
                recorder_ui_wake_backlight();
                s_wake_consumed_touch = false;
                s_pressed_zone = hit_test(tx, ty, &st, &ast);
            }
        }
        return;
    }

    if (s_touch_was_down) {
        s_release_streak++;
        if (s_release_streak < 2U) {
            return;
        }
        s_touch_was_down = false;
        s_release_streak = 0U;

        if (s_wake_consumed_touch) {
            s_wake_consumed_touch = false;
            s_pressed_zone = TZ_NONE;
            return;
        }

        touch_zone_t rel = hit_test(tx, ty, &st, &ast);
        if (s_pressed_zone != TZ_NONE && rel == s_pressed_zone) {
            execute_touch_zone(s_pressed_zone, tx);
        }
        s_pressed_zone = TZ_NONE;
    }
}

void recorder_ui_on_knob_rotate(int delta)
{
    recorder_ui_wake_backlight();
    if (delta == 0) return;

    rec_storage_status_t st;
    rec_audio_status_t ast;
    recorder_storage_get_status(&st);
    recorder_audio_get_status(&ast);

    if (ast.playing) {
        if (s_act.on_seek_delta) {
            s_act.on_seek_delta(delta * 5);
        }
        return;
    }

    if (st.recording) {
        recorder_ui_cycle_visual_mode(delta);
        return;
    }

    if (s_view == UI_VIEW_HOME) {
        if (st.file_count > 0U) {
            s_view = UI_VIEW_LIST;
            s_list_idx = 0;
            s_list_scroll = 0;
            s_dirty = true;
        }
        return;
    }

    if (st.file_count > 0U) {
        int n = (int)st.file_count;
        int next = (s_list_idx + delta) % n;
        if (next < 0) next += n;
        s_list_idx = next;
        s_delete_arm_idx = -1;
        s_dirty = true;
    }
}

void recorder_ui_on_knob_short(void)
{
    recorder_ui_wake_backlight();
    rec_storage_status_t st;
    rec_audio_status_t ast;
    recorder_storage_get_status(&st);
    recorder_audio_get_status(&ast);

    if (ast.playing) {
        if (s_act.on_toggle_pause) {
            s_act.on_toggle_pause();
        }
        return;
    }

    if (s_view == UI_VIEW_LIST && !st.recording) {
        rec_file_info_t files[REC_MAX_FILES];
        size_t cnt = recorder_storage_copy_file_list(files, REC_MAX_FILES);
        if (cnt > 0U && s_list_idx >= 0 && s_list_idx < (int)cnt && s_act.on_start_playback) {
            s_act.on_start_playback(files[s_list_idx].name);
            return;
        }
    }

    if (s_act.on_toggle_record) {
        s_view = UI_VIEW_HOME;
        s_act.on_toggle_record();
    }
}

void recorder_ui_on_return_short(void)
{
    recorder_ui_wake_backlight();
    rec_storage_status_t st;
    rec_audio_status_t ast;
    recorder_storage_get_status(&st);
    recorder_audio_get_status(&ast);

    if (st.recording) {
        if (s_act.on_add_bookmark) {
            s_act.on_add_bookmark();
        }
        return;
    }

    if (ast.playing) {
        rec_file_info_t meta;
        if (recorder_storage_find_file(ast.play_file, &meta) && meta.bookmark_count > 0U) {
            if (s_act.on_jump_next_bookmark) {
                s_act.on_jump_next_bookmark();
            }
        } else if (s_act.on_stop_playback) {
            s_act.on_stop_playback();
        }
        return;
    }

    s_view = (s_view == UI_VIEW_HOME) ? UI_VIEW_LIST : UI_VIEW_HOME;
    s_delete_arm_idx = -1;
    s_dirty = true;
}

const char *recorder_ui_get_state_str(void)
{
    if (opengnd_fw_switcher_is_open()) {
        return "SETTINGS_MENU";
    }
    rec_storage_status_t st;
    rec_audio_status_t ast;
    recorder_storage_get_status(&st);
    recorder_audio_get_status(&ast);
    if (s_low_bat_protect) return "RECORDER_LOW_BAT";
    if (st.recording) return "RECORDER_REC";
    if (ast.playing) return "RECORDER_PLAY";
    if (s_view == UI_VIEW_LIST) return "RECORDER_LIST";
    return "RECORDER_IDLE";
}

void recorder_ui_render(void)
{
    opengnd_lcd_hil_lock();

    const char *ui_st = recorder_ui_get_state_str();
    opengnd_lcd_hil_set_ui_state(ui_st);
    opengnd_lcd_hil_set_network(s_wifi_ssid, s_wifi_active ? s_wifi_ip : "offline", s_wifi_is_ap);
    opengnd_fw_switcher_set_network(s_wifi_ssid, s_wifi_ip, s_wifi_is_ap);

    if (opengnd_fw_switcher_is_open()) {
        opengnd_fw_switcher_render_menu();
        opengnd_lcd_hil_unlock();
        return;
    }

    static rec_file_info_t s_list_copy[REC_MAX_FILES];
    rec_storage_status_t st;
    rec_audio_status_t ast;
    recorder_storage_get_status(&st);
    recorder_audio_get_status(&ast);
    size_t file_cnt = recorder_storage_copy_file_list(s_list_copy, REC_MAX_FILES);

    /* Export HIL telemetry extras */
    ognd_lang_t lang = s_ui_lang;
    opengnd_lcd_hil_set_extra_str("ui_lang", ognd_lang_to_str(lang));
    opengnd_lcd_hil_set_extra_str("storage", recorder_storage_tier_str(st.tier));
    opengnd_lcd_hil_set_extra_int("free_kb", (int)st.free_kb);
    opengnd_lcd_hil_set_extra_int("total_kb", (int)st.total_kb);
    opengnd_lcd_hil_set_extra_bool("recording", st.recording);
    opengnd_lcd_hil_set_extra_bool("playing", ast.playing);
    opengnd_lcd_hil_set_extra_bool("wifi_active", s_wifi_active);
    opengnd_lcd_hil_set_extra_int("file_count", (int)file_cnt);
    opengnd_lcd_hil_set_extra_int("battery_mv", s_bat_mv);
    opengnd_lcd_hil_set_extra_int("battery_pct", s_bat_pct);
    opengnd_lcd_hil_set_extra_bool("screen_dimmed", s_screen_dimmed);

    uint16_t *fb = opengnd_lcd_hil_get_fb();
    opengnd_lcd_hil_clear(OGND_COL_BG);

    draw_top_status_bar(fb, &st, lang);

    if (s_view == UI_VIEW_LIST && !st.recording) {
        render_list_or_player_view(fb, lang, &ast, s_list_copy, file_cnt);
    } else {
        s_view = UI_VIEW_HOME;
        render_home_view(fb, lang, &st, &ast, s_list_copy, file_cnt);
    }

    opengnd_lcd_hil_flush();
    opengnd_lcd_hil_unlock();
}

void recorder_ui_cycle_visual_mode(int delta)
{
    int next = ((int)s_vis_mode + (delta >= 0 ? 1 : -1)) % (int)REC_VIS_COUNT;
    if (next < 0) next += (int)REC_VIS_COUNT;
    s_vis_mode = (rec_visual_mode_t)next;
    s_dirty = true;
}

rec_visual_mode_t recorder_ui_get_visual_mode(void)
{
    return s_vis_mode;
}

const char *recorder_ui_get_visual_mode_str(void)
{
    switch (s_vis_mode) {
        case REC_VIS_CASSETTE: return "cassette";
        case REC_VIS_ASR_LIVE: return "asr_live";
        default:               return "spectrum";
    }
}
