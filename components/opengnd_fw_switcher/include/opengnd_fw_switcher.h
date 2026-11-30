/**
 * @file opengnd_fw_switcher.h
 * @brief OpenGND SKU-01 Unified Physical Controls, Dual-OTA Fast Swap &
 *        Wi-Fi Cloud Self-OTA Firmware Switcher (`v1.3.0` Standard)
 *
 * Provides:
 *   1. Unified 5ms physical key & rotary encoder scanner (`SW4 IO18`, `SW3 IO48`,
 *      `IO47/IO21` encoder + `IO14` push) with startup release gate, multi-key
 *      chord disambiguation (`chord_seen`), and release-based short-press events
 *      that never collide with `opengnd_board_power` (`ognd_pwr_sup`) chords.
 *   2. Dark-locked 320x240 Signal Orange `SETTINGS_MENU` UI renderer (`y=38..198`,
 *      8 visible viewport rows over 11 menu items, 18px row height, live progress bar at `y=200..222`).
 *   3. Instant offline Dual-OTA slot swap (`ota_0` <-> `ota_1`) using
 *      `esp_ota_get_next_update_partition` + `esp_ota_get_partition_description`.
 *   4. Background HTTPS/HTTP Self-OTA pull using internal DRAM task stack &
 *      4KB DMA-safe internal DRAM buffer, with NVS `ota_base_url` override and
 *      automatic fallback (`https://test.opengnd.com` -> `https://opengnd.com`).
 *   5. CORS-enabled REST endpoints (`/api/system/ota-slots`, `/api/system/ota-swap`,
 *      `/api/system/ota-pull`).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef OPENGND_FW_SWITCHER_H
#define OPENGND_FW_SWITCHER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_server.h"
#include "opengnd_i18n.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Shared NVS namespace & OTA base URL override key */
#ifndef OPENGND_NVS_NAMESPACE
#define OPENGND_NVS_NAMESPACE               "ognd_cfg"
#endif

#define OPENGND_NVS_KEY_OTA_BASE_URL        "ota_base_url"
#define OPENGND_FW_SWITCHER_DEFAULT_URL     "https://opengnd.com"
#define OPENGND_FW_SWITCHER_FALLBACK_URL    "https://test.opengnd.com"
#define OPENGND_FW_SWITCHER_MENU_ROWS       8
#define OPENGND_FW_SWITCHER_TOTAL_ITEMS     11

typedef enum {
    OPENGND_PULL_IDLE = 0,
    OPENGND_PULL_DOWNLOADING = 1,
    OPENGND_PULL_VERIFYING = 2,
    OPENGND_PULL_REBOOTING = 3,
    OPENGND_PULL_ERROR = 4,
} opengnd_pull_state_t;

/** Configuration & UI drawing callbacks (drawing callbacks may be NULL on headless builds) */
typedef struct {
    const char *fw_variant; /**< e.g. "agent-hud", "byok-ai-clock", "webota-recovery", "geek-dashboard", "clock-ai-kvm" */
    const char *fw_version; /**< e.g. "1.3.0" */
    void (*fill_rect)(int x, int y, int w, int h, uint16_t color);
    void (*rect_border)(int x, int y, int w, int h, int thickness, uint16_t color);
    void (*draw_text)(int x, int y, int scale, uint16_t color, const char *text);
    void (*flush)(void);
    void (*mark_dirty)(void);
    void (*on_menu_toggled)(bool open);
    void (*on_knob_falling_closed)(void);
    void (*on_lang_changed)(ognd_lang_t lang);
    bool app_manages_settings; /**< Emit short SW4 events without opening the shared menu */
} opengnd_fw_switcher_config_t;

/** App-facing input events emitted by `opengnd_fw_switcher_poll_5ms()` */
typedef struct {
    int  encoder_delta;    /**< Rotary encoder detent delta (+1 CW / -1 CCW) when menu is closed */
    bool knob_short;       /**< `IO14` short press release (35..1200ms, no chord) when menu is closed */
    bool return_short;     /**< `SW3` (`IO48`) short press release (35..1200ms, no chord) when menu is closed */
    bool settings_toggled; /**< Short SW4 in app-managed mode, shared menu toggle otherwise */
} opengnd_fw_input_events_t;

/** Snapshot of menu & OTA state for HIL reporting */
typedef struct {
    bool                 menu_open;
    int                  selected_index;
    bool                 is_ap;
    char                 ip[40];
    char                 running_partition[20];
    char                 other_partition[20];
    bool                 other_valid;
    char                 other_label[48];
    opengnd_pull_state_t pull_state;
    int                  pull_progress;
    uint32_t             pull_received_kb;
    uint32_t             pull_total_kb;
    char                 pull_target[32];
    char                 pull_error[96];
} opengnd_fw_switcher_status_t;

/**
 * @brief Initialize physical controls, slot metadata, and drawing callbacks.
 */
esp_err_t opengnd_fw_switcher_init(const opengnd_fw_switcher_config_t *cfg);

/**
 * @brief Update active network SSID/IP/AP status used for menu banner & pull gating.
 */
void opengnd_fw_switcher_set_network(const char *ssid, const char *ip, bool is_ap);

/**
 * @brief Poll encoder & buttons at 5ms cadence; consumes menu navigation internally
 *        when open and emits app-level events when closed.
 */
void opengnd_fw_switcher_poll_5ms(opengnd_fw_input_events_t *out_events);

/** @brief Return true if `SETTINGS_MENU` overlay is currently active. */
bool opengnd_fw_switcher_is_open(void);

/** @brief Open or close `SETTINGS_MENU`, invoking `on_menu_toggled` and `mark_dirty`. */
void opengnd_fw_switcher_open(bool open);

/** @brief Move selected row cursor (`delta` wrapped across 11 menu items). */
void opengnd_fw_switcher_menu_move(int delta);

/** @brief Execute the currently selected menu row (Fast Swap, Cloud Pull, USB DL, Reboot, Power Off). */
esp_err_t opengnd_fw_switcher_activate_selected(void);

/** @brief Render the 320x240 Dark-Locked Signal Orange `SETTINGS_MENU` via configured callbacks. */
void opengnd_fw_switcher_render_menu(void);

/**
 * @brief Start background Wi-Fi Self-OTA download into inactive OTA slot.
 *
 * Uses internal DRAM stack (8192B) and internal DRAM receive buffer (4096B).
 * If `optional_url` is NULL/empty, uses NVS `ota_base_url` or defaults to
 * `https://test.opengnd.com` with automatic fallback to `https://opengnd.com`.
 */
esp_err_t opengnd_fw_switcher_start_cloud_pull(const char *variant_id, const char *optional_url);

/**
 * @brief Switch boot partition to the opposite OTA slot (if valid) and soft-reboot after 500ms.
 */
esp_err_t opengnd_fw_switcher_swap_other_slot(void);

/**
 * @brief Copy current switcher & OTA pull snapshot (thread-safe).
 */
void opengnd_fw_switcher_get_status(opengnd_fw_switcher_status_t *out_status);

/**
 * @brief Register `/api/system/ota-slots`, `/api/system/ota-swap`,
 *        `/api/system/ota-pull`, and `/api/v1/system/lang` CORS REST routes.
 */
esp_err_t opengnd_fw_switcher_register_httpd(httpd_handle_t srv);

/** @brief Get active UI language (`OGND_LANG_EN` by default). */
ognd_lang_t opengnd_fw_switcher_get_lang(void);

/**
 * @brief Update active UI language, export HIL `ui_lang`, optionally persist
 *        to NVS (`"ognd_cfg"` / `"ui_lang"`), and invoke `on_lang_changed` / `mark_dirty`.
 */
esp_err_t opengnd_fw_switcher_set_lang(ognd_lang_t lang, bool persist_nvs);

#ifdef __cplusplus
}
#endif

#endif /* OPENGND_FW_SWITCHER_H */
