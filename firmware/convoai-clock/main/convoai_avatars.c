/**
 * @file convoai_avatars.c
 * @brief Procedural Anti-Aliased 80x80 Cartoon Mascot Renderer (6 Characters x 5 Frames)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "convoai_avatars.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* RGB565 LE palette (zero tech-blue or cyber-purple) */
#define COL_STAGE       CONVOAI_AVATAR_STAGE_LE /* #12151B */
#define COL_DARK_SHELL  0x2126U /* #232730 */
#define COL_BLACK_INK   0x0841U /* #090A0C */
#define COL_ORANGE      0xFA80U /* #FF5500 */
#define COL_ORANGE_HI   0xFC04U /* #FF8020 */
#define COL_ORANGE_DK   0x8200U /* #804000 */
#define COL_GREEN       0x15D0U /* #10B981 */
#define COL_GREEN_DK    0x0AE7U /* #085C38 */
#define COL_AMBER       0xFCC1U /* #F59E0B */
#define COL_GOLD        0xFE86U /* #FFD230 */
#define COL_CREAM       0xF79EU /* #F4F2EC */
#define COL_WARM_GRAY   0xCE59U /* #CBCBC8 */
#define COL_SKIN        0xFE34U /* #FCC4A0 */
#define COL_CORAL       0xFB2BU /* #FF655A */
#define COL_RED         0xEA28U /* #EF4444 */
#define COL_WHITE       0xFFFFU /* #FFFFFF */

static inline uint16_t to_be(uint16_t le)
{
    return (uint16_t)((le >> 8U) | (le << 8U));
}

static void put_px(uint16_t *fb_be, int x, int y, uint16_t col_le)
{
    if (x < 0 || x >= CONVOAI_AVATAR_W || y < 0 || y >= CONVOAI_AVATAR_H) {
        return;
    }
    fb_be[y * CONVOAI_AVATAR_W + x] = to_be(col_le);
}

static void fill_circle(uint16_t *fb_be, int cx, int cy, int r, uint16_t col_le)
{
    int r2 = r * r;
    for (int dy = -r; dy <= r; ++dy) {
        for (int dx = -r; dx <= r; ++dx) {
            if (dx * dx + dy * dy <= r2) {
                put_px(fb_be, cx + dx, cy + dy, col_le);
            }
        }
    }
}

static void fill_rect(uint16_t *fb_be, int x, int y, int w, int h, uint16_t col_le)
{
    uint16_t be = to_be(col_le);
    for (int dy = 0; dy < h; ++dy) {
        int py = y + dy;
        if (py < 0 || py >= CONVOAI_AVATAR_H) continue;
        for (int dx = 0; dx < w; ++dx) {
            int px = x + dx;
            if (px < 0 || px >= CONVOAI_AVATAR_W) continue;
            fb_be[py * CONVOAI_AVATAR_W + px] = be;
        }
    }
}

static void fill_rrect(uint16_t *fb_be, int x, int y, int w, int h, int r, uint16_t col_le)
{
    if (r < 0) r = 0;
    int r2_4 = 4 * r * r;
    uint16_t be = to_be(col_le);
    for (int dy = 0; dy < h; ++dy) {
        int py = y + dy;
        if (py < 0 || py >= CONVOAI_AVATAR_H) continue;
        int inset = 0;
        int cy_rel = -1;
        if (dy < r) cy_rel = dy;
        else if (dy >= h - r) cy_rel = (h - 1) - dy;
        if (cy_rel >= 0) {
            int cy2 = 2 * r - 1 - 2 * cy_rel;
            int cy2_sq = cy2 * cy2;
            while (inset < r) {
                int cx2 = 2 * r - 1 - 2 * inset;
                if (cx2 * cx2 + cy2_sq <= r2_4) break;
                inset++;
            }
        }
        for (int px = x + inset; px < x + w - inset; ++px) {
            if (px >= 0 && px < CONVOAI_AVATAR_W) {
                fb_be[py * CONVOAI_AVATAR_W + px] = be;
            }
        }
    }
}

static void draw_eyes_and_mouth(uint16_t *fb_be,
                                int lx, int rx, int ey, int my,
                                uint16_t eye_col, uint16_t mouth_col,
                                convoai_avatar_frame_t frame)
{
    if (frame == CONVOAI_AV_FRAME_BLINK) {
        fill_rect(fb_be, lx - 4, ey, 8, 2, eye_col);
        fill_rect(fb_be, rx - 4, ey, 8, 2, eye_col);
    } else if (frame == CONVOAI_AV_FRAME_HAPPY) {
        /* "^ ^" happy arcs */
        for (int i = -3; i <= 3; ++i) {
            int oy = (abs(i) >= 2) ? 1 : 0;
            put_px(fb_be, lx + i, ey + oy, eye_col);
            put_px(fb_be, lx + i, ey + oy - 1, eye_col);
            put_px(fb_be, rx + i, ey + oy, eye_col);
            put_px(fb_be, rx + i, ey + oy - 1, eye_col);
        }
    } else {
        fill_circle(fb_be, lx, ey, 4, eye_col);
        fill_circle(fb_be, rx, ey, 4, eye_col);
        put_px(fb_be, lx - 1, ey - 2, COL_WHITE);
        put_px(fb_be, rx - 1, ey - 2, COL_WHITE);
    }

    /* Mouth */
    if (frame == CONVOAI_AV_FRAME_SPEAK_HIGH) {
        fill_rrect(fb_be, (lx + rx) / 2 - 7, my - 3, 14, 9, 3, mouth_col);
        fill_rect(fb_be, (lx + rx) / 2 - 4, my + 2, 8, 2, COL_CORAL);
    } else if (frame == CONVOAI_AV_FRAME_SPEAK_LOW) {
        fill_rrect(fb_be, (lx + rx) / 2 - 5, my - 1, 10, 5, 2, mouth_col);
    } else if (frame == CONVOAI_AV_FRAME_HAPPY) {
        fill_rrect(fb_be, (lx + rx) / 2 - 7, my - 1, 14, 5, 2, mouth_col);
    } else {
        fill_rect(fb_be, (lx + rx) / 2 - 5, my, 10, 2, mouth_col);
        put_px(fb_be, (lx + rx) / 2 - 6, my - 1, mouth_col);
        put_px(fb_be, (lx + rx) / 2 + 5, my - 1, mouth_col);
    }
}

static void render_nova(uint16_t *fb_be, convoai_avatar_frame_t frame)
{
    /* Twin signal-orange antennas + sleek cream-white space helmet + dark visor */
    fill_rect(fb_be, 26, 7, 3, 10, COL_WARM_GRAY);
    fill_rect(fb_be, 51, 7, 3, 10, COL_WARM_GRAY);
    fill_circle(fb_be, 27, 6, 4, (frame >= CONVOAI_AV_FRAME_SPEAK_LOW) ? COL_GREEN : COL_ORANGE);
    fill_circle(fb_be, 52, 6, 4, (frame >= CONVOAI_AV_FRAME_SPEAK_LOW) ? COL_GREEN : COL_ORANGE);

    /* Ear pods */
    fill_rrect(fb_be, 8, 30, 10, 22, 4, COL_ORANGE);
    fill_rrect(fb_be, 62, 30, 10, 22, 4, COL_ORANGE);

    /* Body shoulders */
    fill_rrect(fb_be, 22, 62, 36, 16, 6, COL_ORANGE);
    fill_rrect(fb_be, 30, 66, 20, 8, 3, COL_DARK_SHELL);

    /* Helmet */
    fill_rrect(fb_be, 15, 16, 50, 48, 16, COL_CREAM);
    fill_rrect(fb_be, 21, 24, 38, 32, 10, COL_BLACK_INK);

    uint16_t eye_c = (frame >= CONVOAI_AV_FRAME_SPEAK_LOW) ? COL_GREEN : COL_ORANGE_HI;
    draw_eyes_and_mouth(fb_be, 31, 49, 37, 48, eye_c, COL_ORANGE, frame);
}

static void render_bmo(uint16_t *fb_be, convoai_avatar_frame_t frame)
{
    fill_rrect(fb_be, 14, 7, 52, 66, 11, COL_GREEN_DK);
    fill_rrect(fb_be, 17, 9, 44, 62, 9, COL_GREEN);
    fill_rrect(fb_be, 22, 15, 34, 34, 7, COL_BLACK_INK);
    fill_rrect(fb_be, 25, 18, 28, 28, 5, COL_CREAM);
    draw_eyes_and_mouth(fb_be, 32, 46, 28, 38, COL_GREEN_DK, COL_GREEN_DK, frame);
    fill_rrect(fb_be, 23, 54, 21, 7, 3, COL_GREEN_DK);
    fill_circle(fb_be, 50, 57, 4, COL_ORANGE);
    fill_rrect(fb_be, 28, 65, 23, 3, 1, COL_WHITE);
}

static void render_mia(uint16_t *fb_be, convoai_avatar_frame_t frame)
{
    /* Studio-headphone coach with warm orange headband & bright coral cheeks */
    fill_rrect(fb_be, 10, 16, 60, 32, 22, COL_ORANGE);
    fill_rrect(fb_be, 15, 21, 50, 28, 18, COL_STAGE);
    fill_rrect(fb_be, 8, 32, 11, 22, 5, COL_DARK_SHELL);
    fill_rrect(fb_be, 61, 32, 11, 22, 5, COL_DARK_SHELL);
    fill_rect(fb_be, 10, 36, 4, 14, COL_ORANGE);
    fill_rect(fb_be, 66, 36, 4, 14, COL_ORANGE);

    /* Shoulders & mic boom */
    fill_rrect(fb_be, 22, 63, 36, 15, 6, COL_GREEN_DK);
    fill_rrect(fb_be, 31, 66, 18, 10, 4, COL_GREEN);

    /* Face & hair */
    fill_circle(fb_be, 40, 41, 21, COL_SKIN);
    fill_rrect(fb_be, 20, 18, 40, 16, 10, COL_DARK_SHELL);
    fill_circle(fb_be, 26, 45, 3, COL_CORAL);
    fill_circle(fb_be, 54, 45, 3, COL_CORAL);

    draw_eyes_and_mouth(fb_be, 32, 48, 39, 50, COL_BLACK_INK, COL_CORAL, frame);

    /* Mic boom */
    fill_rect(fb_be, 13, 49, 16, 2, COL_WARM_GRAY);
    fill_circle(fb_be, 30, 50, 3, (frame >= CONVOAI_AV_FRAME_SPEAK_LOW) ? COL_GREEN : COL_ORANGE);
}

static void render_marcus(uint16_t *fb_be, convoai_avatar_frame_t frame)
{
    /* Sharp desk interviewer with amber glasses & Signal Orange tie */
    fill_rrect(fb_be, 20, 61, 40, 17, 6, COL_DARK_SHELL);
    fill_rect(fb_be, 38, 63, 4, 14, COL_ORANGE);

    /* Head & hair */
    fill_rrect(fb_be, 20, 18, 40, 44, 14, COL_SKIN);
    fill_rrect(fb_be, 18, 12, 44, 16, 8, COL_BLACK_INK);

    /* Eyes */
    draw_eyes_and_mouth(fb_be, 31, 49, 37, 50, COL_BLACK_INK, COL_ORANGE_DK, frame);

    /* Crisp amber glasses frame */
    fill_rect(fb_be, 23, 31, 15, 2, COL_AMBER);
    fill_rect(fb_be, 42, 31, 15, 2, COL_AMBER);
    fill_rect(fb_be, 38, 35, 4, 2, COL_AMBER);
    fill_rect(fb_be, 23, 42, 15, 2, COL_AMBER);
    fill_rect(fb_be, 42, 42, 15, 2, COL_AMBER);
    fill_rect(fb_be, 23, 31, 2, 13, COL_AMBER);
    fill_rect(fb_be, 36, 31, 2, 13, COL_AMBER);
    fill_rect(fb_be, 42, 31, 2, 13, COL_AMBER);
    fill_rect(fb_be, 55, 31, 2, 13, COL_AMBER);
}

static void render_duck(uint16_t *fb_be, convoai_avatar_frame_t frame)
{
    /* Dr. Quack: bright golden duck + green architect goggles + orange bill */
    fill_circle(fb_be, 40, 15, 7, COL_GOLD);
    fill_rrect(fb_be, 22, 62, 36, 16, 6, COL_GREEN_DK);
    fill_circle(fb_be, 40, 40, 23, COL_GOLD);

    /* Green architect goggles on forehead */
    fill_rrect(fb_be, 20, 19, 40, 11, 4, COL_DARK_SHELL);
    fill_circle(fb_be, 31, 24, 5, COL_GREEN);
    fill_circle(fb_be, 49, 24, 5, COL_GREEN);

    /* Eyes */
    if (frame == CONVOAI_AV_FRAME_BLINK) {
        fill_rect(fb_be, 27, 37, 6, 2, COL_BLACK_INK);
        fill_rect(fb_be, 47, 37, 6, 2, COL_BLACK_INK);
    } else {
        fill_circle(fb_be, 30, 36, 3, COL_BLACK_INK);
        fill_circle(fb_be, 50, 36, 3, COL_BLACK_INK);
        put_px(fb_be, 29, 35, COL_WHITE);
        put_px(fb_be, 49, 35, COL_WHITE);
    }

    /* Orange duck bill (opens on SPEAK frames) */
    fill_rrect(fb_be, 28, 43, 24, 8, 4, COL_ORANGE);
    if (frame == CONVOAI_AV_FRAME_SPEAK_HIGH) {
        fill_rrect(fb_be, 32, 51, 16, 7, 3, COL_RED);
        fill_rrect(fb_be, 30, 56, 20, 4, 2, COL_ORANGE);
    } else if (frame == CONVOAI_AV_FRAME_SPEAK_LOW) {
        fill_rrect(fb_be, 32, 51, 16, 4, 2, COL_RED);
    } else {
        fill_rrect(fb_be, 30, 50, 20, 4, 2, COL_ORANGE_HI);
    }
}

static void render_duo(uint16_t *fb_be, convoai_avatar_frame_t frame)
{
    /* Nova (left) + Dr. Quack (right) sharing a broadcast mic */
    /* Left mini Nova */
    fill_circle(fb_be, 23, 35, 16, COL_CREAM);
    fill_rrect(fb_be, 12, 26, 22, 18, 6, COL_BLACK_INK);
    fill_circle(fb_be, 18, 34, 2, COL_ORANGE);
    fill_circle(fb_be, 28, 34, 2, COL_ORANGE);
    if (frame >= CONVOAI_AV_FRAME_SPEAK_LOW) {
        fill_rect(fb_be, 20, 39, 6, 3, COL_GREEN);
    }

    /* Right mini Quack */
    fill_circle(fb_be, 57, 35, 16, COL_GOLD);
    fill_circle(fb_be, 52, 31, 2, COL_BLACK_INK);
    fill_circle(fb_be, 62, 31, 2, COL_BLACK_INK);
    fill_rrect(fb_be, 49, 36, 16, (frame == CONVOAI_AV_FRAME_SPEAK_HIGH) ? 8 : 5, 2, COL_ORANGE);

    /* Center studio podcast mic */
    fill_rrect(fb_be, 34, 48, 12, 18, 5, COL_DARK_SHELL);
    fill_rrect(fb_be, 36, 50, 8, 8, 3, (frame >= CONVOAI_AV_FRAME_SPEAK_LOW) ? COL_GREEN : COL_ORANGE);
    fill_rect(fb_be, 39, 66, 2, 10, COL_WARM_GRAY);
    fill_rrect(fb_be, 31, 74, 18, 3, 1, COL_WARM_GRAY);
}

static void render_panda(uint16_t *fb_be, convoai_avatar_frame_t frame)
{
    /* Mochi Panda */
    fill_circle(fb_be, 20, 20, 9, COL_BLACK_INK);
    fill_circle(fb_be, 60, 20, 9, COL_BLACK_INK);
    fill_rrect(fb_be, 22, 62, 36, 16, 6, COL_DARK_SHELL);
    fill_rect(fb_be, 32, 64, 16, 4, COL_GREEN);

    fill_circle(fb_be, 40, 42, 23, COL_CREAM);
    fill_circle(fb_be, 29, 38, 7, COL_BLACK_INK);
    fill_circle(fb_be, 51, 38, 7, COL_BLACK_INK);

    draw_eyes_and_mouth(fb_be, 29, 51, 38, 51, COL_WHITE, COL_ORANGE, frame);
    fill_circle(fb_be, 40, 45, 3, COL_BLACK_INK);
}

static void render_pointed_ears(uint16_t *fb_be, uint16_t outer, uint16_t inner)
{
    for (int y = 13; y < 34; ++y) {
        int width = y - 12;
        fill_rect(fb_be, 20, y, width, 1, outer);
        fill_rect(fb_be, 60 - width, y, width, 1, outer);
        if (width > 6) {
            fill_rect(fb_be, 23, y, width - 6, 1, inner);
            fill_rect(fb_be, 63 - width, y, width - 6, 1, inner);
        }
    }
}

static void render_neko(uint16_t *fb_be, convoai_avatar_frame_t frame)
{
    render_pointed_ears(fb_be, COL_DARK_SHELL, COL_CORAL);
    fill_rrect(fb_be, 22, 49, 36, 25, 12, COL_DARK_SHELL);
    fill_rrect(fb_be, 16, 25, 48, 33, 16, COL_DARK_SHELL);
    fill_rrect(fb_be, 28, 54, 24, 4, 2, COL_ORANGE);
    fill_circle(fb_be, 40, 58, 3, COL_GOLD);
    draw_eyes_and_mouth(fb_be, 30, 50, 38, 47, COL_GOLD, COL_CORAL, frame);
}

static void render_fox(uint16_t *fb_be, convoai_avatar_frame_t frame)
{
    render_pointed_ears(fb_be, COL_ORANGE, COL_DARK_SHELL);
    fill_rrect(fb_be, 22, 49, 36, 25, 12, COL_ORANGE);
    fill_rrect(fb_be, 14, 23, 52, 35, 17, COL_ORANGE);
    fill_rrect(fb_be, 17, 39, 24, 15, 7, COL_CREAM);
    fill_rrect(fb_be, 39, 39, 24, 15, 7, COL_CREAM);
    draw_eyes_and_mouth(fb_be, 30, 50, 37, 47, COL_BLACK_INK, COL_BLACK_INK, frame);
}

const char *convoai_avatar_display_name(const char *avatar_id, ognd_lang_t lang)
{
    const char *id = (avatar_id && avatar_id[0]) ? avatar_id : "nova";
    if (strcasecmp(id, "bmo") == 0) {
        return ognd_i18n_pick5(lang, "Bit-01", "比特仔", "比特仔", "ビット君", "비트");
    }
    if (strcasecmp(id, "neko") == 0) {
        return ognd_i18n_pick5(lang, "Mittens", "奈奈喵", "奈奈喵", "ミケちゃん", "나비");
    }
    if (strcasecmp(id, "fox") == 0) {
        return ognd_i18n_pick5(lang, "Sparky", "暖焰狐", "暖焰狐", "カルシファー", "불꽃요정");
    }
    if (strcasecmp(id, "mia") == 0) {
        return "Mia";
    }
    if (strcasecmp(id, "marcus") == 0) {
        return "Marcus";
    }
    if (strcasecmp(id, "duck") == 0) {
        return ognd_i18n_pick5(lang, "Dr. Quack", "呱博士", "呱博士", "ダック博士", "오리박사");
    }
    if (strcasecmp(id, "duo") == 0) {
        return ognd_i18n_pick5(lang, "Live Duo", "双人播客", "雙人播客", "デュオ", "듀오");
    }
    if (strcasecmp(id, "panda") == 0) {
        return ognd_i18n_pick5(lang, "Mochi", "糯米团", "糯米團", "もち丸", "모찌");
    }
    return ognd_i18n_pick5(lang, "Nova", "星诺", "星諾", "ノヴァ", "노바");
}

void convoai_avatar_render_be(const char *avatar_id,
                              convoai_avatar_frame_t frame,
                              uint16_t *dst_be,
                              size_t dst_pixels)
{
    if (!dst_be || dst_pixels < CONVOAI_AVATAR_PIXELS) {
        return;
    }

    uint16_t stage_be = to_be(COL_STAGE);
    for (size_t i = 0; i < CONVOAI_AVATAR_PIXELS; ++i) {
        dst_be[i] = stage_be;
    }

    const char *id = (avatar_id && avatar_id[0]) ? avatar_id : "nova";
    if (strcasecmp(id, "bmo") == 0) {
        render_bmo(dst_be, frame);
    } else if (strcasecmp(id, "neko") == 0) {
        render_neko(dst_be, frame);
    } else if (strcasecmp(id, "fox") == 0) {
        render_fox(dst_be, frame);
    } else if (strcasecmp(id, "mia") == 0) {
        render_mia(dst_be, frame);
    } else if (strcasecmp(id, "marcus") == 0) {
        render_marcus(dst_be, frame);
    } else if (strcasecmp(id, "duck") == 0) {
        render_duck(dst_be, frame);
    } else if (strcasecmp(id, "duo") == 0) {
        render_duo(dst_be, frame);
    } else if (strcasecmp(id, "panda") == 0) {
        render_panda(dst_be, frame);
    } else {
        render_nova(dst_be, frame);
    }
}
