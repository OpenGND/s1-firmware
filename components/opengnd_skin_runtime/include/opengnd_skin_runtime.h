/**
 * @file opengnd_skin_runtime.h
 * @brief OpenGND SKU-01 Zero-Recompile `.gndskin` Hot-Swap Runtime Engine
 *
 * Implements the shared byte-level `.gndskin` v1.0 container contract:
 *   - Uncompressed POSIX `ustar` TAR archive (512-byte header, `"ustar"` at
 *     offset 257, octal header checksum at 148..155, 4,096-byte Flash sector
 *     alignment)
 *   - `manifest.json` (`schemaVersion: "1.0"`, `targetSku: "SKU-01"`, palette,
 *     layout `clockStyle`, AI `persona`, sprite & audio maps)
 *   - `sprites/<name>.rgb565` (`"OGS1"` 16-byte header + byte-swapped big-endian
 *     RGB565 frames matching `NV3031A` `BOARD_LCD_RGB565_BYTE_SWAP=1`)
 *   - `audio/<name>.wav` (16-bit PCM mono 16,000 Hz RIFF `WAVE`)
 *   - Dual-tier storage routing:
 *       1. `/sdcard/skins/<id>/` (atomic `.staging.part` + `rename` when SDMMC
 *          is mounted and writable)
 *       2. `emote_gen` (`0xF00000`, 1,024 KB Flash partition) erase + write +
 *          zero-copy `esp_partition_mmap` XIP mapping
 *   - NVS persistence in `"ognd_cfg"` & zero-reboot live hot-reload callbacks
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef OPENGND_SKIN_RUNTIME_H
#define OPENGND_SKIN_RUNTIME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Container & binary format constants */
#define OPENGND_SKIN_SCHEMA_VERSION     "1.0"
#define OPENGND_SKIN_TARGET_SKU         "SKU-01"
#define OPENGND_GNDSKIN_BLOCK_BYTES     512U
#define OPENGND_GNDSKIN_ALIGN_BYTES     4096U
#define OPENGND_EMOTE_GEN_MAX_BYTES     (1024U * 1024U)
#define OPENGND_OGS1_HEADER_BYTES       16U
#define OPENGND_OGS1_MAX_FRAMES         24U
#define OPENGND_OGS1_MAX_FPS            30U

/** NVS keys stored inside shared `"ognd_cfg"` namespace (all <= 15 chars) */
#define OPENGND_NVS_KEY_SKIN_ID         "skin_id"
#define OPENGND_NVS_KEY_SKIN_NAME       "skin_name"
#define OPENGND_NVS_KEY_CLOCK_STYLE     "clock_style"
#define OPENGND_NVS_KEY_SKIN_TIER       "skin_tier"
#define OPENGND_NVS_KEY_WAKE_WORD       "wake_word"
#define OPENGND_NVS_KEY_VOICE_ID        "voice_id"

/**
 * @brief Binary 16-byte header for `sprites/<name>.rgb565` (`OGS1` v1)
 *
 * Multi-byte integer fields in the 16-byte header are Little-Endian;
 * pixel payload at offset 16.. is Big-Endian RGB565 (`RGB565_BE`).
 */
typedef struct __attribute__((packed)) {
    char     magic[4];       /**< ASCII `"OGS1"` (`0x4F, 0x47, 0x53, 0x31`) */
    uint16_t width;          /**< Frame width in pixels (`1..320`, LE) */
    uint16_t height;         /**< Frame height in pixels (`1..240`, LE) */
    uint16_t frame_count;    /**< Animation frame count (`1..24`, LE) */
    uint16_t fps;            /**< Playback frame rate (`1..30`, LE) */
    uint32_t payload_bytes;  /**< Must strictly equal `width * height * 2 * frame_count` (LE) */
} opengnd_ogs1_header_t;

/** Color palette (`#RRGGBB` CSS hex strings) */
typedef struct {
    char bg[12];
    char primary[12];
    char accent[12];
    char text[12];
    char muted[12];
} opengnd_skin_palette_t;

/** Clock & companion sprite layout descriptor */
typedef struct {
    char     clock_style[24]; /**< `"digital-mono" | "flip-card" | "nixie-tube" | "minimal-rams" | "arcade-hud"` */
    int16_t  clock_x;
    int16_t  clock_y;
    bool     show_seconds;
    bool     show_climate;
    int16_t  pet_x;
    int16_t  pet_y;
    uint16_t pet_width;
    uint16_t pet_height;
} opengnd_skin_layout_t;

/** AI companion persona bundled inside the `.gndskin` pack */
typedef struct {
    char  name[48];
    char  wake_word[32];
    char  voice_id[32];
    float speaking_rate;
    char  system_prompt[384];
} opengnd_skin_persona_t;

/** Active / parsed `.gndskin` metadata snapshot */
typedef struct {
    char                   id[48];
    char                   name[64];
    char                   author[48];
    char                   license[32];
    char                   storage_tier[24]; /**< `"builtin" | "sdcard" | "flash_emote_gen"` */
    opengnd_skin_palette_t palette;
    opengnd_skin_layout_t  layout;
    opengnd_skin_persona_t persona;
    uint32_t               sprite_count;
    uint32_t               audio_count;
} opengnd_skin_meta_t;

/** Live hot-reload callback invoked immediately after a `.gndskin` pack activates */
typedef void (*opengnd_skin_reload_cb_t)(const opengnd_skin_meta_t *active_skin);

/**
 * @brief Attach mandatory OpenGND Studio CORS headers to an HTTP response.
 */
void opengnd_skin_set_cors_headers(httpd_req_t *req);

/**
 * @brief Initialize the OpenGND Skin Runtime and restore persisted skin state.
 *
 * Restores active skin metadata from NVS `"ognd_cfg"`, `/sdcard/skins/<id>/manifest.json`,
 * or memory-maps `emote_gen` (`0xF00000`) if a valid POSIX `ustar` `.gndskin` is stored.
 * Safe to call multiple times; registers `on_reload` if non-NULL.
 *
 * @param on_reload Optional callback fired whenever a new `.gndskin` is hot-loaded.
 * @return ESP_OK on success.
 */
esp_err_t opengnd_skin_runtime_init(opengnd_skin_reload_cb_t on_reload);

/**
 * @brief Register an additional hot-reload listener callback (up to 4 listeners).
 */
esp_err_t opengnd_skin_runtime_subscribe(opengnd_skin_reload_cb_t on_reload);

/**
 * @brief Copy the currently active skin metadata snapshot (thread-safe).
 */
esp_err_t opengnd_skin_runtime_get_active(opengnd_skin_meta_t *out_meta);

/**
 * @brief Validate an in-memory `.gndskin` POSIX `ustar` archive buffer.
 *
 * Verifies:
 *   1. 512-byte block framing, `"ustar"` magic at header offset 257, and octal header checksums
 *   2. Presence and schema of `manifest.json` (`targetSku == "SKU-01"`, valid `clockStyle`, safe `id`)
 *   3. Every `sprites/<name>.rgb565` member's 16-byte `"OGS1"` header & exact `payload_bytes` match
 *   4. Optional `audio/<name>.wav` RIFF/WAVE framing
 *
 * @param buf         Pointer to archive bytes.
 * @param len         Archive byte length.
 * @param out_meta    Populated metadata on success (may be NULL).
 * @param err_msg     Human-readable error buffer on failure (may be NULL).
 * @param err_msg_len Capacity of `err_msg`.
 * @return ESP_OK if valid, or `ESP_ERR_INVALID_ARG` / `ESP_ERR_INVALID_CRC` / `ESP_ERR_INVALID_SIZE`.
 */
esp_err_t opengnd_skin_runtime_validate_archive(const uint8_t *buf, size_t len,
                                                opengnd_skin_meta_t *out_meta,
                                                char *err_msg, size_t err_msg_len);

/**
 * @brief Zero-copy lookup of an asset inside the memory-mapped `emote_gen` `.gndskin` archive.
 *
 * @param member_path Relative path inside `.gndskin`, e.g. `"sprites/idle.rgb565"`.
 * @param out_data    Receives XIP pointer into `esp_partition_mmap` region.
 * @param out_len     Receives exact byte length of the member.
 * @return ESP_OK if found and mapped, `ESP_ERR_NOT_FOUND` otherwise.
 */
esp_err_t opengnd_skin_runtime_find_mmap_member(const char *member_path,
                                                const uint8_t **out_data,
                                                size_t *out_len);

/**
 * @brief Register Skin Runtime HTTP routes on an `esp_http_server` instance:
 *   - `GET  /api/v1/skin/current`
 *   - `POST /api/v1/skin/upload`
 *   - `OPTIONS /api/v1/skin/current` & `OPTIONS /api/v1/skin/upload` (if wildcard OPTIONS not used)
 */
esp_err_t opengnd_skin_runtime_register_httpd(httpd_handle_t server);

#ifdef __cplusplus
}
#endif

#endif /* OPENGND_SKIN_RUNTIME_H */
