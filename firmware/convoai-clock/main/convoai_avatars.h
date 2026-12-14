/**
 * @file convoai_avatars.h
 * @brief Procedural Anti-Aliased 80x80 Cartoon Mascots for ConvoAI Clock (Dark-Locked Palette)
 *
 * Strictly uses OpenGND hardware palette (Signal Orange #FF5500, Phosphor Green #10B981,
 * Warm Amber #F59E0B, Cream #F4F5F7, Stage #12151B) with zero banned tech-blue/cyber-purple.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CONVOAI_AVATARS_H
#define CONVOAI_AVATARS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "opengnd_i18n.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CONVOAI_AVATAR_W        80
#define CONVOAI_AVATAR_H        80
#define CONVOAI_AVATAR_PIXELS   (CONVOAI_AVATAR_W * CONVOAI_AVATAR_H)
#define CONVOAI_AVATAR_STAGE_LE 0x10A3U /* #12151B */

typedef enum {
    CONVOAI_AV_FRAME_IDLE = 0,
    CONVOAI_AV_FRAME_BLINK = 1,
    CONVOAI_AV_FRAME_SPEAK_LOW = 2,
    CONVOAI_AV_FRAME_SPEAK_HIGH = 3,
    CONVOAI_AV_FRAME_HAPPY = 4,
} convoai_avatar_frame_t;

const char *convoai_avatar_display_name(const char *avatar_id, ognd_lang_t lang);
void convoai_avatar_render_be(const char *avatar_id,
                              convoai_avatar_frame_t frame,
                              uint16_t *dst_be,
                              size_t dst_pixels);

#ifdef __cplusplus
}
#endif

#endif /* CONVOAI_AVATARS_H */
