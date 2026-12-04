/**
 * @file opengnd_webota.c
 * @brief Implementation of OpenGND Cable-Free Local WebOTA & NVS Config Console
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "opengnd_webota.h"
#include "opengnd_board_power.h"
#include "opengnd_fw_switcher.h"
#include "opengnd_skin_runtime.h"
#include "webota_ui_html.h"
#include "board_pins.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_format.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "opengnd_webota";

#define OTA_RECV_BUF_SIZE       4096
#define CONFIG_MAX_BODY_SIZE    4096

static httpd_handle_t s_httpd = NULL;
static volatile bool s_ota_in_progress = false;
static char s_fw_variant[32] = "opengnd-clock";
static char s_fw_version[24] = "1.3.0";
static opengnd_config_updated_cb_t s_on_config_save = NULL;

/* -------------------------------------------------------------------------
 * Delayed Reboot Helper (allows HTTP 200 TCP ACK flush before reset)
 * ------------------------------------------------------------------------- */
static void delayed_reboot_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Executing scheduled soft reboot into target partition...");
    opengnd_power_soft_reboot();
}

static void delayed_usb_download_timer_cb(void *arg)
{
    (void)arg;
    opengnd_reboot_to_usb_download();
}

static void delayed_shutdown_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    opengnd_power_shutdown();
    vTaskDelete(NULL);
}

static void schedule_reboot_ms(uint32_t delay_ms)
{
    esp_timer_handle_t timer = NULL;
    const esp_timer_create_args_t args = {
        .callback = &delayed_reboot_timer_cb,
        .name = "ognd_reboot",
    };
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, (uint64_t)delay_ms * 1000ULL);
    } else {
        opengnd_power_soft_reboot();
    }
}

/* -------------------------------------------------------------------------
 * Shared NVS String Helpers
 * ------------------------------------------------------------------------- */
esp_err_t opengnd_nvs_get_str(const char *key, char *out_buf, size_t out_buf_size, const char *default_val)
{
    if (!key || !out_buf || out_buf_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    out_buf[0] = '\0';
    if (default_val) {
        snprintf(out_buf, out_buf_size, "%s", default_val);
    }

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(OPENGND_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }

    size_t len = out_buf_size;
    err = nvs_get_str(h, key, out_buf, &len);
    nvs_close(h);
    return err;
}

esp_err_t opengnd_nvs_set_str(const char *key, const char *value)
{
    if (!key || !value) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(OPENGND_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* -------------------------------------------------------------------------
 * Anti-Brick Rollback Confirmation (Compatible with BOTH Factory Bootloaders)
 * -------------------------------------------------------------------------
 * Retail units shipped < 2026-08-29 run a non-rollback bootloader that leaves
 * `otadata` state at `ESP_OTA_IMG_NEW` without transitioning to `PENDING_VERIFY`.
 * Units flashed >= 2026-08-29 transition `NEW -> PENDING_VERIFY`.
 * Rule: Confirm ONLY `PENDING_VERIFY`; allow `NEW`/`VALID`/`UNDEFINED` as
 * normal baseline boot without rewriting `otadata` or locking out future OTA.
 * ------------------------------------------------------------------------- */
esp_err_t opengnd_webota_mark_app_valid(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        return ESP_ERR_NOT_FOUND;
    }

    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    esp_err_t err = esp_ota_get_state_partition(running, &ota_state);
    if (err == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_LOGI(TAG, "Partition '%s' passed boot self-check; confirming VALID.", running->label);
            return esp_ota_mark_app_valid_cancel_rollback();
        }
        if (ota_state == ESP_OTA_IMG_NEW) {
            ESP_LOGI(TAG, "Partition '%s' in NEW state (non-rollback bootloader baseline); normal pass.", running->label);
        }
    }
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * HTTP Route Handlers
 * ------------------------------------------------------------------------- */
static esp_err_t send_json_error(httpd_req_t *req, const char *http_status, const char *message)
{
    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_status(req, http_status);
    httpd_resp_set_type(req, "application/json");
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", message);
    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json_str) {
        httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
        free(json_str);
    } else {
        httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
    }
    return ESP_OK;
}

static esp_err_t cors_preflight_options_handler(httpd_req_t *req)
{
    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* GET / and GET /update -> Embedded HTML Console */
static esp_err_t index_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, OPENGND_WEBOTA_INDEX_HTML, sizeof(OPENGND_WEBOTA_INDEX_HTML) - 1);
}

/* GET /api/status -> Device, Partition & Masked NVS Status */
static esp_err_t status_get_handler(httpd_req_t *req)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next_ota = esp_ota_get_next_update_partition(NULL);

    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    const char *state_str = "factory_or_fixed";
    if (running && esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        switch (ota_state) {
            case ESP_OTA_IMG_VALID:          state_str = "valid (rollback armed)"; break;
            case ESP_OTA_IMG_PENDING_VERIFY: state_str = "pending_verify"; break;
            case ESP_OTA_IMG_NEW:            state_str = "new"; break;
            default:                         state_str = "undefined"; break;
        }
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "sku", BOARD_SKU_ID);
    cJSON_AddStringToObject(root, "fw_variant", s_fw_variant);
    cJSON_AddStringToObject(root, "fw_version", s_fw_version);
    cJSON_AddStringToObject(root, "idf_version", esp_get_idf_version());
    cJSON_AddBoolToObject(root, "pins_verified", (OPENGND_PINS_VERIFIED != 0));
    cJSON_AddStringToObject(root, "running_partition", running ? running->label : "unknown");
    cJSON_AddNumberToObject(root, "ota_slot_kb", next_ota ? (double)(next_ota->size / 1024U) : 0.0);
    cJSON_AddStringToObject(root, "ota_state", state_str);
    cJSON_AddNumberToObject(root, "free_heap", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000LL));

    /* Populate non-sensitive config & masked API key indicator */
    cJSON *cfg = cJSON_CreateObject();
    char buf[160];
    opengnd_nvs_get_str(OPENGND_NVS_KEY_WIFI_SSID, buf, sizeof(buf), "");
    cJSON_AddStringToObject(cfg, "wifi_ssid", buf);
    opengnd_nvs_get_str(OPENGND_NVS_KEY_API_BASE_URL, buf, sizeof(buf), "");
    cJSON_AddStringToObject(cfg, "api_base_url", buf);
    opengnd_nvs_get_str(OPENGND_NVS_KEY_MODEL_NAME, buf, sizeof(buf), "");
    cJSON_AddStringToObject(cfg, "model_name", buf);
    opengnd_nvs_get_str(OPENGND_NVS_KEY_TIMEZONE, buf, sizeof(buf), "UTC0");
    cJSON_AddStringToObject(cfg, "timezone", buf);
    opengnd_nvs_get_str(OPENGND_NVS_KEY_GITHUB_USER, buf, sizeof(buf), "");
    cJSON_AddStringToObject(cfg, "github_user", buf);
    opengnd_nvs_get_str(OPENGND_NVS_KEY_HEALTH_URL, buf, sizeof(buf), "");
    cJSON_AddStringToObject(cfg, "health_url", buf);
    opengnd_nvs_get_str(OPENGND_NVS_KEY_OTA_BASE_URL, buf, sizeof(buf), "");
    cJSON_AddStringToObject(cfg, "ota_base_url", buf);

    if (opengnd_nvs_get_str(OPENGND_NVS_KEY_API_KEY, buf, sizeof(buf), "") == ESP_OK && strlen(buf) >= 4) {
        char hint[16];
        size_t klen = strlen(buf);
        snprintf(hint, sizeof(hint), "***%.4s", &buf[klen - 4]);
        memset(buf, 0, sizeof(buf));
        cJSON_AddBoolToObject(cfg, "has_api_key", true);
        cJSON_AddStringToObject(cfg, "api_key_hint", hint);
    } else {
        cJSON_AddBoolToObject(cfg, "has_api_key", false);
        cJSON_AddStringToObject(cfg, "api_key_hint", "");
    }
    cJSON_AddItemToObject(root, "config", cfg);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) {
        return send_json_error(req, "500 Internal Server Error", "JSON allocation failed");
    }

    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    free(out);
    return res;
}

/* POST /api/config -> Save Wi-Fi / BYOK / Dashboard NVS Parameters */
static esp_err_t config_post_handler(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > CONFIG_MAX_BODY_SIZE) {
        return send_json_error(req, "400 Bad Request", "Invalid JSON payload length");
    }

    char *body = (char *)calloc(1, req->content_len + 1);
    if (!body) {
        return send_json_error(req, "500 Internal Server Error", "Out of memory");
    }

    size_t received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, body + received, req->content_len - received);
        if (r <= 0) {
            free(body);
            return send_json_error(req, "400 Bad Request", "Incomplete request body");
        }
        received += (size_t)r;
    }

    cJSON *json = cJSON_Parse(body);
    memset(body, 0, (size_t)req->content_len);
    free(body);
    if (!json) {
        return send_json_error(req, "400 Bad Request", "Malformed JSON");
    }

    bool wifi_changed = false;
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(json, "wifi_ssid");
    if (cJSON_IsString(ssid) && ssid->valuestring) {
        char prev_ssid[64] = {0};
        opengnd_nvs_get_str(OPENGND_NVS_KEY_WIFI_SSID, prev_ssid, sizeof(prev_ssid), "");
        if (strcmp(prev_ssid, ssid->valuestring) != 0) {
            opengnd_nvs_set_str(OPENGND_NVS_KEY_WIFI_SSID, ssid->valuestring);
            wifi_changed = true;
        }
    }

    const cJSON *pass = cJSON_GetObjectItemCaseSensitive(json, "wifi_pass");
    if (cJSON_IsString(pass) && pass->valuestring && pass->valuestring[0] != '\0') {
        opengnd_nvs_set_str(OPENGND_NVS_KEY_WIFI_PASS, pass->valuestring);
        wifi_changed = true;
    }

    const cJSON *base_url = cJSON_GetObjectItemCaseSensitive(json, "api_base_url");
    if (cJSON_IsString(base_url) && base_url->valuestring) {
        opengnd_nvs_set_str(OPENGND_NVS_KEY_API_BASE_URL, base_url->valuestring);
    }

    const cJSON *api_key = cJSON_GetObjectItemCaseSensitive(json, "api_key");
    if (cJSON_IsString(api_key) && api_key->valuestring && api_key->valuestring[0] != '\0') {
        opengnd_nvs_set_str(OPENGND_NVS_KEY_API_KEY, api_key->valuestring);
    }

    const cJSON *model = cJSON_GetObjectItemCaseSensitive(json, "model_name");
    if (cJSON_IsString(model) && model->valuestring) {
        opengnd_nvs_set_str(OPENGND_NVS_KEY_MODEL_NAME, model->valuestring);
    }

    const cJSON *tz = cJSON_GetObjectItemCaseSensitive(json, "timezone");
    if (cJSON_IsString(tz) && tz->valuestring && tz->valuestring[0] != '\0') {
        opengnd_nvs_set_str(OPENGND_NVS_KEY_TIMEZONE, tz->valuestring);
    }

    const cJSON *gh = cJSON_GetObjectItemCaseSensitive(json, "github_user");
    if (cJSON_IsString(gh) && gh->valuestring) {
        opengnd_nvs_set_str(OPENGND_NVS_KEY_GITHUB_USER, gh->valuestring);
    }

    const cJSON *health = cJSON_GetObjectItemCaseSensitive(json, "health_url");
    if (cJSON_IsString(health) && health->valuestring) {
        opengnd_nvs_set_str(OPENGND_NVS_KEY_HEALTH_URL, health->valuestring);
    }

    const cJSON *ota_base = cJSON_GetObjectItemCaseSensitive(json, "ota_base_url");
    if (cJSON_IsString(ota_base) && ota_base->valuestring) {
        opengnd_nvs_set_str(OPENGND_NVS_KEY_OTA_BASE_URL, ota_base->valuestring);
    }

    const cJSON *reboot_flag = cJSON_GetObjectItemCaseSensitive(json, "reboot");
    bool do_reboot = cJSON_IsTrue(reboot_flag);
    cJSON_Delete(json);

    if (s_on_config_save) {
        s_on_config_save(wifi_changed);
    }

    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);

    if (do_reboot) {
        schedule_reboot_ms(800);
    }
    return ESP_OK;
}

/* POST /update -> Streaming Raw .bin Firmware OTA Handler with Anti-Brick Checks */
static esp_err_t ota_upload_post_handler(httpd_req_t *req)
{
    if (s_ota_in_progress) {
        return send_json_error(req, "409 Conflict", "Another OTA update is currently in progress");
    }

    if (req->content_len < sizeof(esp_image_header_t)) {
        return send_json_error(req, "400 Bad Request", "Payload too small to be a valid ESP32 image");
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part || update_part == running) {
        return send_json_error(req, "500 Internal Server Error", "No inactive OTA partition available in partition table");
    }

    /* Foolproof Guard 1: Enforce target OTA partition capacity ceiling */
    if (req->content_len > update_part->size) {
        ESP_LOGE(TAG, "Rejected oversized image (%u bytes > slot '%s' %lu bytes)",
                 (unsigned)req->content_len, update_part->label, (unsigned long)update_part->size);
        return send_json_error(req, "413 Payload Too Large",
                               "Firmware binary exceeds target OTA partition capacity");
    }

    char *buf = (char *)malloc(OTA_RECV_BUF_SIZE);
    if (!buf) {
        return send_json_error(req, "500 Internal Server Error", "Failed to allocate OTA stream buffer");
    }

    s_ota_in_progress = true;
    esp_ota_handle_t ota_handle = 0;
    bool ota_started = false;
    size_t remaining = (size_t)req->content_len;
    size_t written_total = 0;

    ESP_LOGI(TAG, "Starting WebOTA upload (%u bytes) -> target partition '%s' @ 0x%lx",
             (unsigned)remaining, update_part->label, (unsigned long)update_part->address);

    while (remaining > 0) {
        size_t to_read = remaining < OTA_RECV_BUF_SIZE ? remaining : OTA_RECV_BUF_SIZE;
        int recv_len = httpd_req_recv(req, buf, to_read);
        if (recv_len <= 0) {
            if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            ESP_LOGE(TAG, "Socket disconnected mid-OTA after %u bytes; aborting safely.", (unsigned)written_total);
            if (ota_started) {
                esp_ota_abort(ota_handle);
            }
            free(buf);
            s_ota_in_progress = false;
            return ESP_FAIL;
        }

        /* Foolproof Guard 2: Verify ESP32 0xE9 magic byte BEFORE touching flash */
        if (!ota_started) {
            uint8_t magic = (uint8_t)buf[0];
            if (magic == '-') {
                free(buf);
                s_ota_in_progress = false;
                return send_json_error(req, "415 Unsupported Media Type",
                                       "Send raw binary body (Content-Type: application/octet-stream), not multipart form");
            }
            if (magic != ESP_IMAGE_HEADER_MAGIC) {
                ESP_LOGE(TAG, "Invalid firmware magic byte 0x%02X (expected 0xE9)", magic);
                free(buf);
                s_ota_in_progress = false;
                return send_json_error(req, "400 Bad Request",
                                       "Invalid firmware header magic (expected 0xE9 ESP32 app binary)");
            }
            if ((size_t)recv_len >= sizeof(esp_image_header_t)) {
                const esp_image_header_t *hdr = (const esp_image_header_t *)buf;
                if (hdr->chip_id != 0x0009U) { /* 0x0009 = ESP32-S3 */
                    ESP_LOGE(TAG, "Chip ID mismatch: got 0x%04X (expected 0x0009 ESP32-S3)", hdr->chip_id);
                    free(buf);
                    s_ota_in_progress = false;
                    return send_json_error(req, "400 Bad Request",
                                           "Wrong target MCU binary (expected ESP32-S3 chip_id 0x0009)");
                }
            }

            esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
                free(buf);
                s_ota_in_progress = false;
                return send_json_error(req, "500 Internal Server Error", "esp_ota_begin failed");
            }
            ota_started = true;
        }

        esp_err_t err = esp_ota_write(ota_handle, buf, (size_t)recv_len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed at offset %u: %s", (unsigned)written_total, esp_err_to_name(err));
            esp_ota_abort(ota_handle);
            free(buf);
            s_ota_in_progress = false;
            return send_json_error(req, "500 Internal Server Error", "Flash write error during OTA");
        }

        written_total += (size_t)recv_len;
        remaining -= (size_t)recv_len;
    }

    free(buf);

    /* Foolproof Guard 3: Full image checksum / SHA-256 verification */
    esp_err_t err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end image validation failed: %s", esp_err_to_name(err));
        s_ota_in_progress = false;
        return send_json_error(req, "400 Bad Request", "Corrupt firmware image (checksum/digest verification failed)");
    }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        s_ota_in_progress = false;
        return send_json_error(req, "500 Internal Server Error", "Failed to switch otadata boot slot");
    }

    s_ota_in_progress = false;
    ESP_LOGI(TAG, "WebOTA complete (%u bytes). Next boot partition: '%s'. Scheduling reboot...",
             (unsigned)written_total, update_part->label);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "next_partition", update_part->label);
    cJSON_AddNumberToObject(resp, "bytes_written", (double)written_total);
    char *json_out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);

    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    if (json_out) {
        httpd_resp_send(req, json_out, HTTPD_RESP_USE_STRLEN);
        free(json_out);
    } else {
        httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    }

    schedule_reboot_ms(1000);
    return ESP_OK;
}

/* POST /api/assets/emote -> Hot-Swap `emote_gen` (0xF00000, 1MB) Skin/Emote Asset Pack */
static esp_err_t emote_asset_post_handler(httpd_req_t *req)
{
    if (s_ota_in_progress) {
        return send_json_error(req, "409 Conflict", "Another flash write is currently in progress");
    }

    const esp_partition_t *emote_part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "emote_gen");
    if (!emote_part) {
        return send_json_error(req, "404 Not Found", "Partition 'emote_gen' not present in partition table");
    }

    if (req->content_len < 64 || req->content_len > emote_part->size) {
        return send_json_error(req, "413 Payload Too Large",
                               "Asset pack size must be between 64B and 1024KB (emote_gen limit)");
    }

    char *buf = (char *)malloc(OTA_RECV_BUF_SIZE);
    if (!buf) {
        return send_json_error(req, "500 Internal Server Error", "Out of memory");
    }

    s_ota_in_progress = true;
    size_t erase_len = (req->content_len + 4095U) & ~4095U;
    if (erase_len > emote_part->size) {
        erase_len = emote_part->size;
    }

    esp_err_t err = esp_partition_erase_range(emote_part, 0, erase_len);
    if (err != ESP_OK) {
        free(buf);
        s_ota_in_progress = false;
        return send_json_error(req, "500 Internal Server Error", "Failed to erase emote_gen partition");
    }

    size_t remaining = req->content_len;
    size_t offset = 0;
    while (remaining > 0) {
        size_t to_read = remaining < OTA_RECV_BUF_SIZE ? remaining : OTA_RECV_BUF_SIZE;
        int r = httpd_req_recv(req, buf, to_read);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            free(buf);
            s_ota_in_progress = false;
            return ESP_FAIL;
        }
        err = esp_partition_write(emote_part, offset, buf, (size_t)r);
        if (err != ESP_OK) {
            free(buf);
            s_ota_in_progress = false;
            return send_json_error(req, "500 Internal Server Error", "Flash write failed on emote_gen");
        }
        offset += (size_t)r;
        remaining -= (size_t)r;
    }

    free(buf);
    s_ota_in_progress = false;
    ESP_LOGI(TAG, "Updated 'emote_gen' skin/emote partition (%u bytes @ 0x%lx)",
             (unsigned)offset, (unsigned long)emote_part->address);

    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true,\"partition\":\"emote_gen\"}", HTTPD_RESP_USE_STRLEN);
}

/* POST /api/reboot -> Soft Reboot (with RTC_GPIO7 power latch preserved) */
static esp_err_t reboot_post_handler(httpd_req_t *req)
{
    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    schedule_reboot_ms(600);
    return ESP_OK;
}

/* POST /api/system/usb-download -> Hands-Free Reboot into ROM USB Download Mode */
static esp_err_t usb_download_post_handler(httpd_req_t *req)
{
    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true,\"mode\":\"usb_download\"}", HTTPD_RESP_USE_STRLEN);

    esp_timer_handle_t timer = NULL;
    const esp_timer_create_args_t args = {
        .callback = &delayed_usb_download_timer_cb,
        .name = "ognd_usbdl",
    };
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, 600000ULL); /* 600ms TCP flush window */
    } else {
        opengnd_reboot_to_usb_download();
    }
    return ESP_OK;
}

/* POST /api/system/poweroff -> Safe Software Power-Off (`Q3`/`Q1` cut) */
static esp_err_t poweroff_post_handler(httpd_req_t *req)
{
    opengnd_skin_set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true,\"mode\":\"poweroff\"}", HTTPD_RESP_USE_STRLEN);
    xTaskCreate(delayed_shutdown_task, "ognd_pwroff", 3072, NULL, 5, NULL);
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * mDNS Service Advertisement (`http://opengnd-clock.local/`)
 * ------------------------------------------------------------------------- */
static void start_mdns_service(const char *hostname, uint16_t port)
{
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init skipped or already active");
        return;
    }
    mdns_hostname_set(hostname);
    mdns_instance_name_set(BOARD_MODEL_NAME);

    mdns_txt_item_t txt[] = {
        {"sku", BOARD_SKU_ID},
        {"variant", s_fw_variant},
        {"version", s_fw_version},
        {"ota_path", "/update"},
    };
    mdns_service_add(NULL, "_http", "_tcp", port, txt, sizeof(txt) / sizeof(txt[0]));
    ESP_LOGI(TAG, "mDNS active: http://%s.local/ (OTA: http://%s.local/update)", hostname, hostname);
}

/* -------------------------------------------------------------------------
 * Public Start / Stop Lifecycle
 * ------------------------------------------------------------------------- */
esp_err_t opengnd_webota_start(const opengnd_webota_config_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_httpd) {
        return ESP_OK;
    }

    if (cfg->fw_variant) {
        snprintf(s_fw_variant, sizeof(s_fw_variant), "%s", cfg->fw_variant);
    }
    if (cfg->fw_version) {
        snprintf(s_fw_version, sizeof(s_fw_version), "%s", cfg->fw_version);
    }
    s_on_config_save = cfg->on_config_save;

    const char *host = (cfg->mdns_hostname && cfg->mdns_hostname[0])
                           ? cfg->mdns_hostname
                           : BOARD_DEFAULT_MDNS_HOSTNAME;
    uint16_t port = (cfg->http_port > 0) ? cfg->http_port : 80;

    start_mdns_service(host, port);

    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.server_port = port;
    http_cfg.max_uri_handlers = 64;
    http_cfg.stack_size = 6144;
    http_cfg.recv_wait_timeout = 15;
    http_cfg.send_wait_timeout = 15;
    http_cfg.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t err = httpd_start(&s_httpd, &http_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server on port %u: %s", port, esp_err_to_name(err));
        return err;
    }

    /* Mount OpenGND Skin Runtime & Firmware Switcher REST endpoints */
    opengnd_skin_runtime_register_httpd(s_httpd);
    opengnd_fw_switcher_register_httpd(s_httpd);

    const httpd_uri_t routes[] = {
        {.uri = "/",                        .method = HTTP_GET,     .handler = index_get_handler},
        {.uri = "/update",                  .method = HTTP_GET,     .handler = index_get_handler},
        {.uri = "/update",                  .method = HTTP_POST,    .handler = ota_upload_post_handler},
        {.uri = "/update",                  .method = HTTP_OPTIONS, .handler = cors_preflight_options_handler},
        {.uri = "/api/assets/emote",        .method = HTTP_POST,    .handler = emote_asset_post_handler},
        {.uri = "/api/status",              .method = HTTP_GET,     .handler = status_get_handler},
        {.uri = "/api/config",              .method = HTTP_POST,    .handler = config_post_handler},
        {.uri = "/api/reboot",              .method = HTTP_POST,    .handler = reboot_post_handler},
        {.uri = "/api/system/usb-download", .method = HTTP_POST,    .handler = usb_download_post_handler},
        {.uri = "/api/system/poweroff",     .method = HTTP_POST,    .handler = poweroff_post_handler},
        {.uri = "/api/*",                   .method = HTTP_OPTIONS, .handler = cors_preflight_options_handler},
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        httpd_register_uri_handler(s_httpd, &routes[i]);
    }

    ESP_LOGI(TAG, "OpenGND WebOTA Console listening on port %u (variant=%s v%s)",
             port, s_fw_variant, s_fw_version);
    return ESP_OK;
}

httpd_handle_t opengnd_webota_get_httpd_handle(void)
{
    return s_httpd;
}

esp_err_t opengnd_webota_stop(void)
{
    if (!s_httpd) {
        return ESP_OK;
    }
    esp_err_t err = httpd_stop(s_httpd);
    s_httpd = NULL;
    mdns_free();
    return err;
}

esp_err_t opengnd_webota_enter_safe_mode(const char *fw_variant, const char *fw_version)
{
    opengnd_power_latch_on();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t ev_err = esp_event_loop_create_default();
    if (ev_err != ESP_OK && ev_err != ESP_ERR_INVALID_STATE) {
        return ev_err;
    }
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t ap_cfg = {0};
    snprintf((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid),
             "OpenGND-Rescue-%02X%02X", mac[4], mac[5]);
    ap_cfg.ap.ssid_len = (uint8_t)strlen((const char *)ap_cfg.ap.ssid);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    const opengnd_webota_config_t ota_cfg = {
        .fw_variant = fw_variant ? fw_variant : "safe-mode-rescue",
        .fw_version = fw_version ? fw_version : "1.3.0",
        .mdns_hostname = BOARD_DEFAULT_MDNS_HOSTNAME,
        .http_port = 80,
        .on_config_save = NULL,
    };
    ESP_ERROR_CHECK(opengnd_webota_start(&ota_cfg));
    opengnd_webota_mark_app_valid();

    ESP_LOGW(TAG, "=== SAFE-MODE RESCUE ACTIVE === Join Wi-Fi '%s' -> http://192.168.4.1/update",
             (const char *)ap_cfg.ap.ssid);
    return ESP_OK;
}
