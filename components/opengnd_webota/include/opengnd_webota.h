/**
 * @file opengnd_webota.h
 * @brief OpenGND Cable-Free Local WebOTA & NVS Configuration Console Component
 *
 * Provides:
 *   1. mDNS advertisement (`http://opengnd-clock.local/` & `/update`)
 *   2. Embedded zero-dependency single-page WebUI for Wi-Fi, BYOK API Key /
 *      Ollama configuration, and drag-and-drop `.bin` firmware switching
 *   3. Streaming OTA receiver with anti-brick protections:
 *        - ESP32 magic byte (`0xE9`) verification prior to flash erase
 *        - Partition size boundary enforcement
 *        - Mid-transfer disconnect `esp_ota_abort()` protection
 *        - Bootloader rollback confirmation (`esp_ota_mark_app_valid_cancel_rollback`)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef OPENGND_WEBOTA_H
#define OPENGND_WEBOTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Shared NVS namespace across all OpenGND SKU-01 firmware variants */
#define OPENGND_NVS_NAMESPACE           "ognd_cfg"

/* Standardized NVS Keys */
#define OPENGND_NVS_KEY_WIFI_SSID       "wifi_ssid"
#define OPENGND_NVS_KEY_WIFI_PASS       "wifi_pass"
#define OPENGND_NVS_KEY_API_BASE_URL    "api_base"
#define OPENGND_NVS_KEY_API_KEY         "api_key"
#define OPENGND_NVS_KEY_MODEL_NAME      "llm_model"
#define OPENGND_NVS_KEY_SYS_PROMPT      "sys_prompt"
#define OPENGND_NVS_KEY_TIMEZONE        "tz_posix"
#define OPENGND_NVS_KEY_GITHUB_USER     "gh_user"
#define OPENGND_NVS_KEY_TICKER_URL      "ticker_url"
#define OPENGND_NVS_KEY_HEALTH_URL      "health_url"
#ifndef OPENGND_NVS_KEY_OTA_BASE_URL
#define OPENGND_NVS_KEY_OTA_BASE_URL    "ota_base_url"
#endif

/** Optional callback invoked after NVS configuration is updated via WebUI */
typedef void (*opengnd_config_updated_cb_t)(bool wifi_changed);

/** Configuration structure for starting the OpenGND WebOTA console */
typedef struct {
    const char *fw_variant;                     /**< e.g. "byok-ai-clock", "geek-dashboard" */
    const char *fw_version;                     /**< Semantic version string, e.g. "0.1.0" */
    const char *mdns_hostname;                  /**< mDNS hostname without .local (NULL -> "opengnd-clock") */
    uint16_t http_port;                         /**< HTTP listen port (0 -> default 80) */
    opengnd_config_updated_cb_t on_config_save; /**< Optional live-reload hook */
} opengnd_webota_config_t;

/**
 * @brief Confirm that the currently booted OTA slot initialized cleanly.
 *
 * Call this in `app_main()` AFTER core drivers and recovery console start.
 * Cancels bootloader rollback if running image is in `ESP_OTA_IMG_PENDING_VERIFY` state.
 *
 * @return ESP_OK on success or if running from factory / already-valid slot.
 */
esp_err_t opengnd_webota_mark_app_valid(void);

/**
 * @brief Start mDNS responder and embedded HTTP WebOTA + NVS config console.
 *
 * @param cfg Pointer to configuration descriptor (must not be NULL).
 * @return ESP_OK on success, or ESP-IDF error code.
 */
esp_err_t opengnd_webota_start(const opengnd_webota_config_t *cfg);

/**
 * @brief Stop the embedded HTTP WebOTA server and free resources.
 */
esp_err_t opengnd_webota_stop(void);

/**
 * @brief Return the active port-80 `httpd_handle_t` (or NULL if not started)
 *        so application protocols (e.g. OpenGND AgentHUD `/api/v1/agent/...`)
 *        can mount additional REST endpoints on the shared HTTP server.
 */
httpd_handle_t opengnd_webota_get_httpd_handle(void);

/**
 * @brief Bring up minimal Safe-Mode Wi-Fi Rescue AP (`OpenGND-Rescue-XXXX`) + WebOTA.
 *
 * Used when the user holds `SW3 (IO48)` for 1.5s..4.0s at boot so recovery
 * succeeds even if normal SPI/I2C/Audio/LLM app initialization is broken or
 * saved STA Wi-Fi credentials are unreachable.
 */
esp_err_t opengnd_webota_enter_safe_mode(const char *fw_variant, const char *fw_version);

/**
 * @brief Helper: Read a UTF-8 string from the shared OpenGND NVS namespace.
 *
 * @param key          NVS key name (<= 15 chars).
 * @param out_buf      Destination buffer.
 * @param out_buf_size Destination buffer capacity including NUL terminator.
 * @param default_val  Fallback string copied if key is absent (may be "").
 * @return ESP_OK if loaded from NVS, ESP_ERR_NVS_NOT_FOUND if fallback used.
 */
esp_err_t opengnd_nvs_get_str(const char *key, char *out_buf, size_t out_buf_size, const char *default_val);

/**
 * @brief Helper: Persist a UTF-8 string into the shared OpenGND NVS namespace.
 *
 * @param key   NVS key name (<= 15 chars).
 * @param value NUL-terminated string to save.
 * @return ESP_OK on commit success.
 */
esp_err_t opengnd_nvs_set_str(const char *key, const char *value);

#ifdef __cplusplus
}
#endif

#endif /* OPENGND_WEBOTA_H */
