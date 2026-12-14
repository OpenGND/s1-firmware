/**
 * @file opengnd_utf8_font.c
 * @brief XIP .rodata 4bpp UTF-8 Decoder, Word-Wrapper & RGB565_BE Alpha-Blend Renderer
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "opengnd_utf8_font.h"

#include <string.h>

#define OGND_UTF8_MAX_WRAP_LINES    128

/* Auto-generated 4bpp .rodata tables in opengnd_utf8_font_table.c */
extern const size_t   g_ognd_font_sparse_count;
extern const uint64_t g_ognd_font_latin_rows[];
extern const uint8_t  g_ognd_font_latin_adv[];
extern const uint64_t g_ognd_font_cyril_rows[];
extern const uint8_t  g_ognd_font_cyril_adv[];
extern const uint64_t g_ognd_font_cjk_sym_rows[];
extern const uint8_t  g_ognd_font_cjk_sym_adv[];
extern const uint64_t g_ognd_font_han_rows[];
extern const uint8_t  g_ognd_font_han_adv[];
extern const uint64_t g_ognd_font_fullwidth_rows[];
extern const uint8_t  g_ognd_font_fullwidth_adv[];
extern const uint16_t g_ognd_font_sparse_cp[];
extern const uint64_t g_ognd_font_sparse_rows[];
extern const uint8_t  g_ognd_font_sparse_adv[];

extern const uint64_t g_ognd_font12_rows[];
extern const uint8_t  g_ognd_font12_adv[];
extern const uint32_t g_ognd_font28_rows[];
extern const uint8_t  g_ognd_font28_adv[];

typedef struct {
    size_t start;
    size_t end;
} utf8_line_span_t;

static inline uint16_t bswap16(uint16_t c)
{
    return (uint16_t)((c >> 8U) | (c << 8U));
}

static inline uint16_t sanitize_blended_rgb565_le(uint16_t px)
{
    switch (px) {
        case 0x0842U: return 0x0841U;
        case 0x10A4U: return 0x1083U;
        case 0x2188U: return 0x2126U;
        case 0xFAD0U: return 0xFA80U;
        case 0x262BU: return 0x15D0U;
        default:      return px;
    }
}

static inline uint16_t blend_rgb565_le(uint16_t bg_le, uint16_t fg_le, uint8_t a4)
{
    if (a4 >= 15U) {
        return sanitize_blended_rgb565_le(fg_le);
    }
    uint32_t a = (uint32_t)a4 * 17U;
    uint32_t inv = 255U - a;

    uint32_t fr = (fg_le >> 11U) & 0x1FU;
    uint32_t fg = (fg_le >> 5U)  & 0x3FU;
    uint32_t fb =  fg_le         & 0x1FU;

    uint32_t br = (bg_le >> 11U) & 0x1FU;
    uint32_t bg = (bg_le >> 5U)  & 0x3FU;
    uint32_t bb =  bg_le         & 0x1FU;

    uint32_t r = (fr * a + br * inv + 127U) / 255U;
    uint32_t g = (fg * a + bg * inv + 127U) / 255U;
    uint32_t b = (fb * a + bb * inv + 127U) / 255U;

    uint16_t merged = (uint16_t)((r << 11U) | (g << 5U) | b);
    return sanitize_blended_rgb565_le(merged);
}

static uint32_t utf8_next_cp(const char *s, size_t len, size_t *io_pos)
{
    size_t i = *io_pos;
    if (i >= len) {
        return 0U;
    }
    uint8_t b0 = (uint8_t)s[i];
    if (b0 < 0x80U) {
        *io_pos = i + 1U;
        return (uint32_t)b0;
    }
    if ((b0 & 0xE0U) == 0xC0U && (i + 1U) < len) {
        uint8_t b1 = (uint8_t)s[i + 1U];
        if ((b1 & 0xC0U) == 0x80U) {
            uint32_t cp = ((uint32_t)(b0 & 0x1FU) << 6U) | (uint32_t)(b1 & 0x3FU);
            *io_pos = i + 2U;
            return (cp >= 0x80U) ? cp : 0x003FU;
        }
    } else if ((b0 & 0xF0U) == 0xE0U && (i + 2U) < len) {
        uint8_t b1 = (uint8_t)s[i + 1U];
        uint8_t b2 = (uint8_t)s[i + 2U];
        if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U) {
            uint32_t cp = ((uint32_t)(b0 & 0x0FU) << 12U) |
                          ((uint32_t)(b1 & 0x3FU) << 6U) |
                          (uint32_t)(b2 & 0x3FU);
            *io_pos = i + 3U;
            return (cp >= 0x800U) ? cp : 0x003FU;
        }
    } else if ((b0 & 0xF8U) == 0xF0U && (i + 3U) < len) {
        uint8_t b1 = (uint8_t)s[i + 1U];
        uint8_t b2 = (uint8_t)s[i + 2U];
        uint8_t b3 = (uint8_t)s[i + 3U];
        if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U && (b3 & 0xC0U) == 0x80U) {
            uint32_t cp = ((uint32_t)(b0 & 0x07U) << 18U) |
                          ((uint32_t)(b1 & 0x3FU) << 12U) |
                          ((uint32_t)(b2 & 0x3FU) << 6U) |
                          (uint32_t)(b3 & 0x3FU);
            *io_pos = i + 4U;
            return (cp >= 0x10000U && cp <= 0x10FFFFU) ? cp : 0x003FU;
        }
    }
    *io_pos = i + 1U;
    return 0x003FU;
}

static inline bool is_zero_width_cp(uint32_t cp)
{
    return (cp >= 0xFE00U && cp <= 0xFE0FU) ||
           (cp >= 0x200BU && cp <= 0x200DU) ||
           cp == 0xFEFFU;
}

static bool lookup_raw_bmp(uint32_t cp, const uint64_t **out_rows, uint8_t *out_adv)
{
    if (cp >= 0x0020U && cp <= 0x024FU) {
        size_t idx = (size_t)(cp - 0x0020U);
        uint8_t adv = g_ognd_font_latin_adv[idx];
        if (adv > 0U) {
            *out_rows = &g_ognd_font_latin_rows[idx * 16U];
            *out_adv = adv;
            return true;
        }
        return false;
    }
    if (cp >= 0x0400U && cp <= 0x04FFU) {
        size_t idx = (size_t)(cp - 0x0400U);
        uint8_t adv = g_ognd_font_cyril_adv[idx];
        if (adv > 0U) {
            *out_rows = &g_ognd_font_cyril_rows[idx * 16U];
            *out_adv = adv;
            return true;
        }
        return false;
    }
    if (cp >= 0x3000U && cp <= 0x30FFU) {
        size_t idx = (size_t)(cp - 0x3000U);
        uint8_t adv = g_ognd_font_cjk_sym_adv[idx];
        if (adv > 0U) {
            *out_rows = &g_ognd_font_cjk_sym_rows[idx * 16U];
            *out_adv = adv;
            return true;
        }
        return false;
    }
    if (cp >= 0x4E00U && cp <= 0x9FA5U) {
        size_t idx = (size_t)(cp - 0x4E00U);
        uint8_t adv = g_ognd_font_han_adv[idx];
        if (adv > 0U) {
            *out_rows = &g_ognd_font_han_rows[idx * 16U];
            *out_adv = adv;
            return true;
        }
        return false;
    }
    if (cp >= 0xFF00U && cp <= 0xFFEFU) {
        size_t idx = (size_t)(cp - 0xFF00U);
        uint8_t adv = g_ognd_font_fullwidth_adv[idx];
        if (adv > 0U) {
            *out_rows = &g_ognd_font_fullwidth_rows[idx * 16U];
            *out_adv = adv;
            return true;
        }
        return false;
    }
    if (cp <= 0xFFFFU && g_ognd_font_sparse_count > 0U) {
        uint16_t key = (uint16_t)cp;
        size_t lo = 0U;
        size_t hi = g_ognd_font_sparse_count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2U;
            uint16_t v = g_ognd_font_sparse_cp[mid];
            if (v == key) {
                *out_rows = &g_ognd_font_sparse_rows[mid * 16U];
                *out_adv = g_ognd_font_sparse_adv[mid];
                return (*out_adv > 0U);
            }
            if (v < key) {
                lo = mid + 1U;
            } else {
                hi = mid;
            }
        }
    }
    return false;
}

static uint32_t map_common_symbol(uint32_t cp)
{
    switch (cp) {
        case 0x1F50A: case 0x1F509: case 0x1F508: return 0x25B6U; /* speaker -> ▶ */
        case 0x1F507: return 0x2717U; /* muted -> ✗ */
        case 0x1F3A4: return 0x25CFU; /* mic -> ● */
        case 0x1F345: return 0x25CEU; /* tomato -> ◎ */
        case 0x1F6D1: case 0x26D4: return 0x274CU; /* stop -> ❌ */
        case 0x1F680: case 0x1F525: case 0x1F4A1: return 0x26A1U; /* bolt/fire/rocket -> ⚡ */
        case 0x00A0:  return 0x0020U; /* NBSP -> space */
        default:      return cp;
    }
}

bool opengnd_utf8_get_glyph(uint32_t codepoint, const uint64_t **out_rows, uint8_t *out_adv)
{
    static const uint64_t s_empty_rows[16] = {0};

    if (is_zero_width_cp(codepoint)) {
        if (out_rows) *out_rows = s_empty_rows;
        if (out_adv)  *out_adv = 0U;
        return true;
    }

    uint32_t mapped = map_common_symbol(codepoint);
    const uint64_t *rows = NULL;
    uint8_t adv = 0U;
    if (lookup_raw_bmp(mapped, &rows, &adv)) {
        if (out_rows) *out_rows = rows;
        if (out_adv)  *out_adv = adv;
        return true;
    }

    if (lookup_raw_bmp(0x25A1U, &rows, &adv) || lookup_raw_bmp(0x003FU, &rows, &adv)) {
        if (out_rows) *out_rows = rows;
        if (out_adv)  *out_adv = adv;
        return true;
    }
    if (out_rows) *out_rows = s_empty_rows;
    if (out_adv)  *out_adv = 6U;
    return false;
}

static void draw_glyph_be(uint16_t *fb_be,
                          int fb_w,
                          int fb_h,
                          int gx,
                          int gy,
                          int glyph_h,
                          int clip_x0,
                          int clip_y0,
                          int clip_x1,
                          int clip_y1,
                          uint16_t fg_le,
                          uint16_t fg_be,
                          const uint64_t *rows)
{
    for (int r = 0; r < glyph_h; ++r) {
        int py = gy + r;
        if (py < clip_y0 || py >= clip_y1 || py < 0 || py >= fb_h) {
            continue;
        }
        uint64_t row_bits = rows[r];
        if (row_bits == 0ULL) {
            continue;
        }
        uint16_t *dst_row = &fb_be[py * fb_w];
        for (int c = 0; c < 16; ++c) {
            uint8_t a4 = (uint8_t)((row_bits >> ((15 - c) * 4)) & 0xFULL);
            if (a4 == 0U) {
                continue;
            }
            int px = gx + c;
            if (px >= clip_x0 && px < clip_x1 && px >= 0 && px < fb_w) {
                if (a4 >= 15U) {
                    dst_row[px] = fg_be;
                } else {
                    uint16_t bg_le = bswap16(dst_row[px]);
                    dst_row[px] = bswap16(blend_rgb565_le(bg_le, fg_le, a4));
                }
            }
        }
    }
}

static void draw_glyph_28px_be(uint16_t *fb_be,
                               int fb_w,
                               int fb_h,
                               int gx,
                               int gy,
                               int clip_x0,
                               int clip_y0,
                               int clip_x1,
                               int clip_y1,
                               uint16_t fg_le,
                               uint16_t fg_be,
                               const uint32_t *rows)
{
    for (int r = 0; r < OGND_UTF8_FONT28_HEIGHT; ++r) {
        int py = gy + r;
        if (py < clip_y0 || py >= clip_y1 || py < 0 || py >= fb_h) {
            continue;
        }
        const uint32_t *row3 = &rows[r * 3];
        if ((row3[0] | row3[1] | row3[2]) == 0U) {
            continue;
        }
        uint16_t *dst_row = &fb_be[py * fb_w];
        for (int c = 0; c < 24; ++c) {
            uint8_t a4 = (uint8_t)((row3[c >> 3] >> ((7 - (c & 7)) * 4)) & 0xFU);
            if (a4 == 0U) {
                continue;
            }
            int px = gx + c;
            if (px >= clip_x0 && px < clip_x1 && px >= 0 && px < fb_w) {
                if (a4 >= 15U) {
                    dst_row[px] = fg_be;
                } else {
                    uint16_t bg_le = bswap16(dst_row[px]);
                    dst_row[px] = bswap16(blend_rgb565_le(bg_le, fg_le, a4));
                }
            }
        }
    }
}

static int span_width(const char *s, size_t start, size_t end)
{
    size_t pos = start;
    int w = 0;
    while (pos < end) {
        uint32_t cp = utf8_next_cp(s, end, &pos);
        if (cp == '\r' || cp == '\n') {
            continue;
        }
        if (cp == '\t') {
            cp = ' ';
        }
        uint8_t adv = 0U;
        opengnd_utf8_get_glyph(cp, NULL, &adv);
        w += (int)adv;
    }
    return w;
}

static int layout_wrapped_lines(const char *utf8_text,
                                int box_w,
                                utf8_line_span_t *out_spans,
                                int max_spans)
{
    if (!utf8_text || utf8_text[0] == '\0' || box_w <= 0) {
        return 0;
    }

    size_t len = strlen(utf8_text);
    size_t pos = 0U;
    size_t line_start = 0U;
    int cur_w = 0;
    bool has_break = false;
    size_t break_start = 0U;
    size_t break_end = 0U;
    int line_count = 0;

    while (pos < len) {
        size_t cp_start = pos;
        uint32_t cp = utf8_next_cp(utf8_text, len, &pos);
        size_t cp_end = pos;

        if (cp == '\r') {
            continue;
        }
        if (cp == '\n') {
            if (line_count < max_spans) {
                out_spans[line_count].start = line_start;
                out_spans[line_count].end = cp_start;
            }
            line_count++;
            line_start = cp_end;
            cur_w = 0;
            has_break = false;
            continue;
        }

        if (cp == '\t') {
            cp = ' ';
        }

        uint8_t adv_u8 = 0U;
        opengnd_utf8_get_glyph(cp, NULL, &adv_u8);
        int adv = (int)adv_u8;
        if (adv == 0) {
            continue;
        }

        if (cp == ' ' && cur_w == 0) {
            /* Skip leading spaces after an automatic wrap */
            line_start = cp_end;
            continue;
        }

        bool is_word_char = (cp > 0x20U && cp < 0x0500U);
        if (cur_w > 0 && (cur_w + adv) > box_w) {
            if (is_word_char && has_break && break_end > line_start) {
                if (line_count < max_spans) {
                    out_spans[line_count].start = line_start;
                    out_spans[line_count].end = break_start;
                }
                line_count++;
                line_start = break_end;
                cur_w = span_width(utf8_text, line_start, cp_start) + adv;
                has_break = false;
                if (cur_w > box_w) {
                    /* Word alone exceeds box width -> break cleanly at cp_start */
                    if (line_count < max_spans) {
                        out_spans[line_count].start = line_start;
                        out_spans[line_count].end = cp_start;
                    }
                    line_count++;
                    line_start = cp_start;
                    cur_w = adv;
                }
            } else {
                if (line_count < max_spans) {
                    out_spans[line_count].start = line_start;
                    out_spans[line_count].end = cp_start;
                }
                line_count++;
                if (cp == ' ') {
                    line_start = cp_end;
                    cur_w = 0;
                } else {
                    line_start = cp_start;
                    cur_w = adv;
                }
                has_break = false;
            }
            continue;
        }

        if (cp == ' ') {
            has_break = true;
            break_start = cp_start;
            break_end = cp_end;
        }
        cur_w += adv;
    }

    if (line_start < len || line_count == 0) {
        if (line_count < max_spans) {
            out_spans[line_count].start = line_start;
            out_spans[line_count].end = len;
        }
        line_count++;
    }

    return (line_count > max_spans) ? max_spans : line_count;
}

int opengnd_utf8_measure_width(const char *utf8_text)
{
    if (!utf8_text || utf8_text[0] == '\0') {
        return 0;
    }
    size_t len = strlen(utf8_text);
    size_t pos = 0U;
    int total_w = 0;
    while (pos < len) {
        uint32_t cp = utf8_next_cp(utf8_text, len, &pos);
        if (cp == '\n') {
            break;
        }
        if (cp == '\r') {
            continue;
        }
        if (cp == '\t') {
            cp = ' ';
        }
        uint8_t adv = 0U;
        opengnd_utf8_get_glyph(cp, NULL, &adv);
        total_w += (int)adv;
    }
    return total_w;
}

int opengnd_utf8_measure_lines(const char *utf8_text, int box_w)
{
    utf8_line_span_t spans[OGND_UTF8_MAX_WRAP_LINES];
    return layout_wrapped_lines(utf8_text, box_w, spans, OGND_UTF8_MAX_WRAP_LINES);
}

int opengnd_utf8_draw_line(uint16_t *fb_be,
                           int fb_w,
                           int fb_h,
                           int x,
                           int y,
                           int max_w,
                           uint16_t color_le,
                           const char *utf8_text)
{
    if (!fb_be || !utf8_text || utf8_text[0] == '\0' || max_w <= 0) {
        return 0;
    }
    uint16_t fg_le = sanitize_blended_rgb565_le(color_le);
    uint16_t fg_be = bswap16(fg_le);
    size_t len = strlen(utf8_text);
    size_t pos = 0U;
    int cx = x;
    int clip_x0 = (x < 0) ? 0 : x;
    int clip_y0 = (y < 0) ? 0 : y;
    int clip_x1 = x + max_w;
    if (clip_x1 > fb_w) clip_x1 = fb_w;
    int clip_y1 = y + OGND_UTF8_FONT_HEIGHT;
    if (clip_y1 > fb_h) clip_y1 = fb_h;

    while (pos < len) {
        uint32_t cp = utf8_next_cp(utf8_text, len, &pos);
        if (cp == '\n') {
            break;
        }
        if (cp == '\r') {
            continue;
        }
        if (cp == '\t') {
            cp = ' ';
        }
        const uint64_t *rows = NULL;
        uint8_t adv = 0U;
        opengnd_utf8_get_glyph(cp, &rows, &adv);
        if (adv == 0U) {
            continue;
        }
        if ((cx - x) + (int)adv > max_w) {
            break;
        }
        draw_glyph_be(fb_be, fb_w, fb_h, cx, y, OGND_UTF8_FONT_HEIGHT,
                      clip_x0, clip_y0, clip_x1, clip_y1, fg_le, fg_be, rows);
        cx += (int)adv;
    }
    return cx - x;
}

int opengnd_utf8_draw_box(uint16_t *fb_be,
                          int fb_w,
                          int fb_h,
                          int x,
                          int y,
                          int w,
                          int h,
                          uint16_t color_le,
                          const char *utf8_text,
                          int scroll_line,
                          int line_gap,
                          int *out_total_lines)
{
    if (out_total_lines) {
        *out_total_lines = 0;
    }
    if (!fb_be || w <= 0 || h < OGND_UTF8_FONT_HEIGHT) {
        return 0;
    }
    if (!utf8_text || utf8_text[0] == '\0') {
        return 0;
    }

    int gap = (line_gap < 0) ? OGND_UTF8_DEFAULT_LINE_GAP : line_gap;
    int stride = OGND_UTF8_FONT_HEIGHT + gap;
    int visible_lines = (h + gap) / stride;
    if (visible_lines < 1) {
        visible_lines = 1;
    }

    utf8_line_span_t spans[OGND_UTF8_MAX_WRAP_LINES];
    int total_lines = layout_wrapped_lines(utf8_text, w, spans, OGND_UTF8_MAX_WRAP_LINES);
    if (out_total_lines) {
        *out_total_lines = total_lines;
    }
    if (total_lines == 0) {
        return 0;
    }

    int max_scroll = total_lines - visible_lines;
    if (max_scroll < 0) {
        max_scroll = 0;
    }
    int start_line = scroll_line;
    if (start_line < 0) start_line = 0;
    if (start_line > max_scroll) start_line = max_scroll;

    uint16_t fg_le = sanitize_blended_rgb565_le(color_le);
    uint16_t fg_be = bswap16(fg_le);
    int clip_x0 = (x < 0) ? 0 : x;
    int clip_y0 = (y < 0) ? 0 : y;
    int clip_x1 = (x + w > fb_w) ? fb_w : (x + w);
    int clip_y1 = (y + h > fb_h) ? fb_h : (y + h);

    int drawn = 0;
    for (int row_i = 0; row_i < visible_lines && (start_line + row_i) < total_lines; ++row_i) {
        const utf8_line_span_t *sp = &spans[start_line + row_i];
        int gy = y + row_i * stride;
        int cx = x;
        size_t pos = sp->start;
        while (pos < sp->end) {
            uint32_t cp = utf8_next_cp(utf8_text, sp->end, &pos);
            if (cp == '\r' || cp == '\n') {
                continue;
            }
            if (cp == '\t') {
                cp = ' ';
            }
            const uint64_t *rows = NULL;
            uint8_t adv = 0U;
            opengnd_utf8_get_glyph(cp, &rows, &adv);
            if (adv == 0U) {
                continue;
            }
            draw_glyph_be(fb_be, fb_w, fb_h, cx, gy, OGND_UTF8_FONT_HEIGHT,
                          clip_x0, clip_y0, clip_x1, clip_y1, fg_le, fg_be, rows);
            cx += (int)adv;
        }
        drawn++;
    }
    return drawn;
}

static void lookup_glyph_12px(uint32_t cp, const uint64_t **out_rows, uint8_t *out_adv)
{
    static const uint64_t s_empty12[12] = {0};
    if (is_zero_width_cp(cp)) {
        if (out_rows) *out_rows = s_empty12;
        if (out_adv)  *out_adv = 0U;
        return;
    }
    if (cp == 0x00A0U || cp == '\t') {
        cp = 0x0020U;
    }
    size_t idx;
    if (cp >= 0x0020U && cp <= 0x007EU) {
        idx = (size_t)(cp - 0x0020U);
    } else if (cp == 0x00B0U) {
        idx = 95U;
    } else {
        idx = (size_t)(0x003FU - 0x0020U); /* '?' */
    }
    if (out_rows) *out_rows = &g_ognd_font12_rows[idx * 12U];
    if (out_adv)  *out_adv = g_ognd_font12_adv[idx];
}

int opengnd_utf8_measure_width_12px(const char *utf8_text)
{
    if (!utf8_text || utf8_text[0] == '\0') {
        return 0;
    }
    size_t len = strlen(utf8_text);
    size_t pos = 0U;
    int total_w = 0;
    while (pos < len) {
        uint32_t cp = utf8_next_cp(utf8_text, len, &pos);
        if (cp == '\n') {
            break;
        }
        if (cp == '\r') {
            continue;
        }
        uint8_t adv = 0U;
        lookup_glyph_12px(cp, NULL, &adv);
        total_w += (int)adv;
    }
    return total_w;
}

int opengnd_utf8_draw_line_12px(uint16_t *fb_be,
                                int fb_w,
                                int fb_h,
                                int x,
                                int y,
                                int max_w,
                                uint16_t color_le,
                                const char *utf8_text)
{
    if (!fb_be || !utf8_text || utf8_text[0] == '\0' || max_w <= 0) {
        return 0;
    }
    uint16_t fg_le = sanitize_blended_rgb565_le(color_le);
    uint16_t fg_be = bswap16(fg_le);
    size_t len = strlen(utf8_text);
    size_t pos = 0U;
    int cx = x;
    int clip_x0 = (x < 0) ? 0 : x;
    int clip_y0 = (y < 0) ? 0 : y;
    int clip_x1 = x + max_w;
    if (clip_x1 > fb_w) clip_x1 = fb_w;
    int clip_y1 = y + OGND_UTF8_FONT12_HEIGHT;
    if (clip_y1 > fb_h) clip_y1 = fb_h;

    while (pos < len) {
        uint32_t cp = utf8_next_cp(utf8_text, len, &pos);
        if (cp == '\n') {
            break;
        }
        if (cp == '\r') {
            continue;
        }
        const uint64_t *rows = NULL;
        uint8_t adv = 0U;
        lookup_glyph_12px(cp, &rows, &adv);
        if (adv == 0U) {
            continue;
        }
        if ((cx - x) + (int)adv > max_w) {
            break;
        }
        draw_glyph_be(fb_be, fb_w, fb_h, cx, y, OGND_UTF8_FONT12_HEIGHT,
                      clip_x0, clip_y0, clip_x1, clip_y1, fg_le, fg_be, rows);
        cx += (int)adv;
    }
    return cx - x;
}

static void lookup_glyph_28px(uint32_t cp, const uint32_t **out_rows, uint8_t *out_adv)
{
    static const uint32_t s_empty28[28 * 3] = {0};
    if (is_zero_width_cp(cp)) {
        if (out_rows) *out_rows = s_empty28;
        if (out_adv)  *out_adv = 0U;
        return;
    }
    if (cp == 0x00A0U || cp == '\t') {
        cp = 0x0020U;
    }
    size_t idx = (cp >= 0x0020U && cp <= 0x007EU)
                     ? (size_t)(cp - 0x0020U)
                     : (size_t)(0x003FU - 0x0020U);
    if (out_rows) *out_rows = &g_ognd_font28_rows[idx * (28U * 3U)];
    if (out_adv)  *out_adv = g_ognd_font28_adv[idx];
}

int opengnd_utf8_measure_width_28px(const char *ascii_text)
{
    if (!ascii_text || ascii_text[0] == '\0') {
        return 0;
    }
    size_t len = strlen(ascii_text);
    size_t pos = 0U;
    int total_w = 0;
    while (pos < len) {
        uint32_t cp = utf8_next_cp(ascii_text, len, &pos);
        if (cp == '\n') {
            break;
        }
        if (cp == '\r') {
            continue;
        }
        uint8_t adv = 0U;
        lookup_glyph_28px(cp, NULL, &adv);
        total_w += (int)adv;
    }
    return total_w;
}

int opengnd_utf8_draw_line_28px(uint16_t *fb_be,
                                int fb_w,
                                int fb_h,
                                int x,
                                int y,
                                int max_w,
                                uint16_t color_le,
                                const char *ascii_text)
{
    if (!fb_be || !ascii_text || ascii_text[0] == '\0' || max_w <= 0) {
        return 0;
    }
    uint16_t fg_le = sanitize_blended_rgb565_le(color_le);
    uint16_t fg_be = bswap16(fg_le);
    size_t len = strlen(ascii_text);
    size_t pos = 0U;
    int cx = x;
    int clip_x0 = (x < 0) ? 0 : x;
    int clip_y0 = (y < 0) ? 0 : y;
    int clip_x1 = x + max_w;
    if (clip_x1 > fb_w) clip_x1 = fb_w;
    int clip_y1 = y + OGND_UTF8_FONT28_HEIGHT;
    if (clip_y1 > fb_h) clip_y1 = fb_h;

    while (pos < len) {
        uint32_t cp = utf8_next_cp(ascii_text, len, &pos);
        if (cp == '\n') {
            break;
        }
        if (cp == '\r') {
            continue;
        }
        const uint32_t *rows = NULL;
        uint8_t adv = 0U;
        lookup_glyph_28px(cp, &rows, &adv);
        if (adv == 0U) {
            continue;
        }
        if ((cx - x) + (int)adv > max_w) {
            break;
        }
        draw_glyph_28px_be(fb_be, fb_w, fb_h, cx, y,
                           clip_x0, clip_y0, clip_x1, clip_y1, fg_le, fg_be, rows);
        cx += (int)adv;
    }
    return cx - x;
}
