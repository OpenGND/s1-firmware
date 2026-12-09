/**
 * @file opengnd_utf8_font.h
 * @brief XIP .rodata 4bpp Anti-Aliased Multi-Size UTF-8 Bitmap Font Engine for OpenGND SKU-01
 *
 * Font Size Tiers:
 *   - 16px Multi-Language Body (4bpp):
 *       U+0020..U+024F (ASCII + Latin Extended)
 *       U+0400..U+04FF (Russian Cyrillic)
 *       U+2000..U+21FF & U+2500..U+27BF (Symbols, Arrows, Box Drawing, Icons)
 *       U+3000..U+30FF (CJK Symbols, Hiragana & Katakana)
 *       U+4E00..U+9FA5 (All 20,902 CJK Unified Ideographs)
 *       U+AC00..U+D7A3 (2,350 KS X 1001 Korean Hangul Syllables)
 *       U+FF00..U+FFEF (Fullwidth & Halfwidth Forms)
 *   - 12px Compact Status Bar (4bpp): U+0020..U+007E + U+00B0 ('°')
 *   - 28px Large Time / Hero Numeric (4bpp): U+0020..U+007E
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef OPENGND_UTF8_FONT_H
#define OPENGND_UTF8_FONT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OGND_UTF8_FONT_HEIGHT       16
#define OGND_UTF8_FONT12_HEIGHT     12
#define OGND_UTF8_FONT28_HEIGHT     28
#define OGND_UTF8_DEFAULT_LINE_GAP  2

/**
 * @brief Look up a 16x16 4bpp glyph (16 x uint64_t rows) and horizontal advance width.
 *        Handles variation selector / zero-width control skipping (`*out_adv == 0`).
 */
bool opengnd_utf8_get_glyph(uint32_t codepoint, const uint64_t **out_rows, uint8_t *out_adv);

/**
 * @brief Measure horizontal pixel width of a single line of 16px UTF-8 text (until NUL or '\n').
 */
int opengnd_utf8_measure_width(const char *utf8_text);

/**
 * @brief Measure total wrapped line count of 16px `utf8_text` inside `box_w` pixels.
 */
int opengnd_utf8_measure_lines(const char *utf8_text, int box_w);

/**
 * @brief Render a single clipped line of 16px 4bpp UTF-8 text into an RGB565_BE framebuffer.
 * @return Horizontal pixel width rendered.
 */
int opengnd_utf8_draw_line(uint16_t *fb_be,
                           int fb_w,
                           int fb_h,
                           int x,
                           int y,
                           int max_w,
                           uint16_t color_le,
                           const char *utf8_text);

/**
 * @brief Render wrapped & scrollable 16px 4bpp UTF-8 text directly into an RGB565_BE framebuffer box.
 */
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
                          int *out_total_lines);

/**
 * @brief Measure horizontal pixel width of a single line of 12px compact status text (ASCII + '°').
 */
int opengnd_utf8_measure_width_12px(const char *utf8_text);

/**
 * @brief Render a single clipped line of 12px 4bpp text (ASCII + UTF-8 '°' U+00B0) into RGB565_BE.
 */
int opengnd_utf8_draw_line_12px(uint16_t *fb_be,
                                int fb_w,
                                int fb_h,
                                int x,
                                int y,
                                int max_w,
                                uint16_t color_le,
                                const char *utf8_text);

/**
 * @brief Measure horizontal pixel width of a single line of 28px large ASCII display text.
 */
int opengnd_utf8_measure_width_28px(const char *ascii_text);

/**
 * @brief Render a single clipped line of 28px 4bpp large ASCII text into RGB565_BE.
 */
int opengnd_utf8_draw_line_28px(uint16_t *fb_be,
                                int fb_w,
                                int fb_h,
                                int x,
                                int y,
                                int max_w,
                                uint16_t color_le,
                                const char *ascii_text);

#ifdef __cplusplus
}
#endif

#endif /* OPENGND_UTF8_FONT_H */
