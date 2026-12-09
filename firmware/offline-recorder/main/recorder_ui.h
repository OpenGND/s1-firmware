/**
 * @file recorder_ui.h
 * @brief PocketNote 320x240 IPS Dark-Locked Signal Orange UI & Power-Saving Backlight
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RECORDER_UI_H
#define RECORDER_UI_H

#include <stdbool.h>
#include <stdint.h>

#include "opengnd_i18n.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    REC_VIS_SPECTRUM = 0,
    REC_VIS_CASSETTE = 1,
    REC_VIS_ASR_LIVE = 2,
    REC_VIS_COUNT    = 3,
} rec_visual_mode_t;

typedef struct {
    void (*on_toggle_record)(void);
    void (*on_add_bookmark)(void);
    void (*on_toggle_wifi)(void);
    void (*on_start_playback)(const char *filename);
    void (*on_stop_playback)(void);
    void (*on_toggle_pause)(void);
    void (*on_seek_delta)(int delta_sec);
    void (*on_seek_abs)(uint32_t target_sec);
    void (*on_jump_next_bookmark)(void);
    void (*on_delete_file)(const char *filename);
} rec_ui_actions_t;

/** @brief Initialize LEDC PWM backlight (GPIO8 @ 5kHz 10-bit) and UI state. */
void recorder_ui_init(void);

/** @brief UI multi-language controls (`OGND_LANG_EN` default). */
void recorder_ui_set_lang(ognd_lang_t lang);
ognd_lang_t recorder_ui_get_lang(void);

/** @brief Register action callbacks invoked by touch & physical controls. */
void recorder_ui_set_actions(const rec_ui_actions_t *actions);

/** @brief Update Wi-Fi status shown in top status badge & footer hint. */
void recorder_ui_set_network_info(bool wifi_active, const char *ip, const char *ssid, bool is_ap);

/** @brief Update battery telemetry and low-battery protection banner. */
void recorder_ui_set_battery_info(int vbat_mv, int pct, bool charging, bool low_bat_protect);

/** @brief Display a brief status toast banner on the main UI. */
void recorder_ui_show_toast(const char *msg, uint32_t duration_ms);

/** @brief Mark screen dirty so next main-loop render pass flushes to LCD. */
void recorder_ui_mark_dirty(void);

/** @brief Consume dirty flag (returns true if redraw is needed). */
bool recorder_ui_take_dirty(void);

/** @brief Restore 100% backlight immediately and reset the 15s recording idle timer. */
void recorder_ui_wake_backlight(void);

/** @brief Switch between Home view (`open=false`) and File List / Playback view (`open=true`). */
void recorder_ui_open_list(bool open);

/** @brief Poll touch at 20ms cadence and enforce 15s recording backlight dimming (`15%`). */
void recorder_ui_tick_20ms(bool allow_touch);

/** @brief Handle rotary encoder detent when `SETTINGS_MENU` is closed. */
void recorder_ui_on_knob_rotate(int delta);

/** @brief Handle `IO14` short press when `SETTINGS_MENU` is closed. */
void recorder_ui_on_knob_short(void);

/** @brief Handle `SW3 (IO48)` short press when `SETTINGS_MENU` is closed. */
void recorder_ui_on_return_short(void);

/** @brief Render active screen (`SETTINGS_MENU`, `REC_HOME`, `REC_LIST`, `REC_PLAY`) to NV3031A. */
void recorder_ui_render(void);

/** @brief Return current UI state identifier for `@@HIL:INFO@@` and `/api/state`. */
const char *recorder_ui_get_state_str(void);

/** @brief Cycle or query active recording visual FX mode (Spectrum / Cassette / ASR Live). */
void recorder_ui_cycle_visual_mode(int delta);
rec_visual_mode_t recorder_ui_get_visual_mode(void);
const char *recorder_ui_get_visual_mode_str(void);

#ifdef __cplusplus
}
#endif

#endif /* RECORDER_UI_H */
