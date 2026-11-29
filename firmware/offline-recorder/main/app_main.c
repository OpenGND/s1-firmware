/**
 * @file app_main.c
 * @brief OpenGND SKU-01 · PocketNote v1.0.0 Offline Meeting Recorder Entrypoint
 *
 * Implements:
 *   - 1-bit SDMMC TF Card (`/sdcard/RECORDINGS`, 16kHz PCM16 WAV) + 1MB SPIFFS
 *     `emote_gen` (`/flashrec`, 8KB/s IMA-ADPCM `.ognd`) seamless fallback
 *   - Crash-safe 5s periodic WAV/OGND header sync + `IO45=0` PA hardware mute
 *   - On-demand Wi-Fi power-saving policy (OFF during recording; woken via UI
 *     `[Wi-Fi 同步]` or USB plug-in; `http://opengnd-recorder.local/` + SoftAP
 *     `OpenGND-Note-XXXX`)
 *   - Low-battery `< 3.32V` pre-UVLO flush-and-save protection before `ognd_pwr_sup`
 *   - Full `SW4` 7-firmware switcher `SETTINGS_MENU` + `WebOTA` + `HIL` integration
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board_pins.h"
#include "opengnd_board_power.h"
#include "opengnd_fw_switcher.h"
#include "opengnd_lcd_hil.h"
#include "opengnd_skin_runtime.h"
#include "opengnd_webota.h"
#include "recorder_asr.h"
#include "recorder_audio.h"
#include "recorder_storage.h"
#include "recorder_touch.h"
#include "recorder_ui.h"
#include "recorder_web_html.h"

#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "pocketnote";

#define FW_VARIANT_STR          "offline-recorder"
#define FW_VERSION_STR          "2.0.0"
#define MDNS_HOSTNAME_STR       "opengnd-recorder"
#define DOWNLOAD_CHUNK_BYTES    4096U
#define WIFI_STA_TIMEOUT_US     10000000LL
#define WIFI_STA_MAX_RETRIES    4

static SemaphoreHandle_t s_wifi_lock = NULL;
static bool s_wifi_active = false;
static bool s_wifi_sta_connecting = false;
static int s_wifi_retries = 0;
static int64_t s_wifi_sta_deadline_us = 0;
static char s_active_ssid[64] = "";
static char s_active_ip[40] = "";
static bool s_is_ap = true;
static bool s_user_slept_wifi_on_usb = false;
static bool s_prev_usb_conn = false;

static volatile bool s_switcher_dirty = false;

/* Battery ADC calibration & pre-UVLO protection */
static adc_cali_handle_t s_bat_cali = NULL;
static int s_bat_mv = 4150;
static int s_bat_pct = 95;
static bool s_bat_chg = false;
static uint8_t s_low_bat_streak = 0U;
static bool s_low_bat_protect = false;

/* -------------------------------------------------------------------------
 * Firmware Switcher Callbacks (`SW4` 7-Firmware Menu)
 * ------------------------------------------------------------------------- */
static void sw_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    opengnd_lcd_hil_fill_rect(x, y, w, h, color);
}

static void sw_rect_border(int x, int y, int w, int h, int thickness, uint16_t color)
{
    opengnd_lcd_hil_rect_border(x, y, w, h, thickness, color);
}

static void sw_draw_text(int x, int y, int scale, uint16_t color, const char *text)
{
    opengnd_lcd_hil_draw_text(x, y, scale, color, text);
}

static void sw_flush(void)
{
    opengnd_lcd_hil_flush();
}

static void sw_mark_dirty(void)
{
    s_switcher_dirty = true;
}

static void safe_stop_recording_and_notify(const char *reason_toast)
{
    rec_storage_status_t st;
    recorder_storage_get_status(&st);
    if (!st.recording) {
        return;
    }
    char saved[48] = {0};
    uint32_t dur = 0U;
    if (recorder_audio_stop_record(saved, sizeof(saved), &dur) == ESP_OK) {
        if (reason_toast && reason_toast[0]) {
            recorder_ui_show_toast(reason_toast, 3500U);
        } else {
            ognd_lang_t lang = recorder_ui_get_lang();
            char msg[80];
            snprintf(msg, sizeof(msg),
                     ognd_i18n_pick(lang, "Saved %s (%lus)", "已保存 %s (%lus)", "已儲存 %s (%lus)"),
                     saved, (unsigned long)dur);
            recorder_ui_show_toast(msg, 3000U);
        }
    }
    recorder_ui_mark_dirty();
}

static void sw_on_menu_toggled(bool open)
{
    recorder_ui_wake_backlight();
    if (open) {
        /* Guarantee clean WAV/OGND flush and PA mute before any OTA swap */
        ognd_lang_t lang = recorder_ui_get_lang();
        safe_stop_recording_and_notify(
            ognd_i18n_pick(lang, "Saved active recording", "已安全保存当前录音", "已安全儲存目前錄音"));
        recorder_audio_stop_playback();
    }
    s_switcher_dirty = true;
    recorder_ui_mark_dirty();
}

static void sw_on_lang_changed(ognd_lang_t lang)
{
    recorder_ui_set_lang(lang);
    s_switcher_dirty = true;
}

/* -------------------------------------------------------------------------
 * On-Demand Wi-Fi Sync Engine (Non-Blocking STA -> SoftAP `OpenGND-Note-XXXX`)
 * ------------------------------------------------------------------------- */
static void sync_network_ui_and_switcher(void)
{
    recorder_ui_set_network_info(s_wifi_active, s_active_ip, s_active_ssid, s_is_ap);
    opengnd_fw_switcher_set_network(s_active_ssid, s_wifi_active ? s_active_ip : "", s_is_ap);
    opengnd_lcd_hil_set_network(s_active_ssid, s_wifi_active ? s_active_ip : "offline", s_is_ap);
}

static void start_softap_locked(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t ap = {0};
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "OpenGND-Note-%02X%02X", mac[4], mac[5]);
    ap.ap.ssid_len = (uint8_t)strlen((const char *)ap.ap.ssid);
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_OPEN;

    (void)esp_wifi_stop();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());

    s_wifi_sta_connecting = false;
    s_wifi_active = true;
    s_is_ap = true;
    snprintf(s_active_ssid, sizeof(s_active_ssid), "%s", (const char *)ap.ap.ssid);
    snprintf(s_active_ip, sizeof(s_active_ip), "192.168.4.1");
    sync_network_ui_and_switcher();
    ESP_LOGI(TAG, "SoftAP Ready: '%s' -> http://192.168.4.1/", s_active_ssid);
}

static void wifi_ev_cb(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (!s_wifi_lock) return;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        (void)esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
        bool connecting = s_wifi_sta_connecting;
        bool active = s_wifi_active;
        if (active && connecting) {
            if (s_wifi_retries < WIFI_STA_MAX_RETRIES) {
                s_wifi_retries++;
                (void)esp_wifi_connect();
            } else {
                ESP_LOGW(TAG, "STA connect retries exhausted; falling back to SoftAP");
                start_softap_locked();
            }
        } else if (active && !s_is_ap) {
            /* Dropped later during STA session -> attempt reconnect */
            (void)esp_wifi_connect();
        }
        xSemaphoreGive(s_wifi_lock);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
        snprintf(s_active_ip, sizeof(s_active_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_is_ap = false;
        s_wifi_sta_connecting = false;
        s_wifi_retries = 0;
        s_wifi_active = true;
        sync_network_ui_and_switcher();
        xSemaphoreGive(s_wifi_lock);
        s_switcher_dirty = true;
        ESP_LOGI(TAG, "STA Connected: http://%s.local/ (%s)", MDNS_HOSTNAME_STR, s_active_ip);
    }
}

static void init_wifi_stack_once(void)
{
    s_wifi_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_ev_cb, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_ev_cb, NULL, NULL));
}

static esp_err_t wifi_sync_set(bool enable, bool user_initiated)
{
    if (!s_wifi_lock) return ESP_ERR_INVALID_STATE;

    if (enable) {
        rec_storage_status_t st;
        recorder_storage_get_status(&st);
        if (st.recording) {
            return ESP_ERR_INVALID_STATE;
        }
    }

    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    if (!enable) {
        s_wifi_sta_connecting = false;
        s_wifi_active = false;
        s_active_ip[0] = '\0';
        s_active_ssid[0] = '\0';
        s_is_ap = true;
        if (user_initiated && usb_serial_jtag_is_connected()) {
            s_user_slept_wifi_on_usb = true;
        }
        (void)esp_wifi_stop();
        sync_network_ui_and_switcher();
        xSemaphoreGive(s_wifi_lock);
        ESP_LOGI(TAG, "Wi-Fi Sync OFF (power-save offline mode)");
        return ESP_OK;
    }

    s_user_slept_wifi_on_usb = false;
    if (s_wifi_active) {
        xSemaphoreGive(s_wifi_lock);
        return ESP_OK;
    }

    char ssid[64] = {0};
    char pass[64] = {0};
    (void)opengnd_nvs_get_str(OPENGND_NVS_KEY_WIFI_SSID, ssid, sizeof(ssid), "");
    (void)opengnd_nvs_get_str(OPENGND_NVS_KEY_WIFI_PASS, pass, sizeof(pass), "");

    if (ssid[0] != '\0') {
        wifi_config_t sta = {0};
        snprintf((char *)sta.sta.ssid, sizeof(sta.sta.ssid), "%.31s", ssid);
        snprintf((char *)sta.sta.password, sizeof(sta.sta.password), "%.63s", pass);
        snprintf(s_active_ssid, sizeof(s_active_ssid), "%s", ssid);
        snprintf(s_active_ip, sizeof(s_active_ip), "connecting...");
        s_is_ap = false;
        s_wifi_retries = 0;
        s_wifi_sta_connecting = true;
        s_wifi_sta_deadline_us = esp_timer_get_time() + WIFI_STA_TIMEOUT_US;
        s_wifi_active = true;

        (void)esp_wifi_stop();
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
        ESP_ERROR_CHECK(esp_wifi_start());
        sync_network_ui_and_switcher();
        ESP_LOGI(TAG, "Wi-Fi Sync ON -> connecting STA '%s'...", s_active_ssid);
    } else {
        start_softap_locked();
    }

    xSemaphoreGive(s_wifi_lock);
    return ESP_OK;
}

static void wifi_poll_sta_timeout(void)
{
    if (!s_wifi_lock) return;
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    if (s_wifi_active && s_wifi_sta_connecting &&
        esp_timer_get_time() >= s_wifi_sta_deadline_us) {
        ESP_LOGW(TAG, "STA connect timeout (10s); falling back to SoftAP");
        start_softap_locked();
    }
    xSemaphoreGive(s_wifi_lock);
}

static void on_webota_config_saved(bool wifi_changed)
{
    if (wifi_changed && s_wifi_active) {
        (void)wifi_sync_set(false, false);
        (void)wifi_sync_set(true, false);
    }
}

/* -------------------------------------------------------------------------
 * HTTP REST Endpoints & Signal Orange Local File Center
 * ------------------------------------------------------------------------- */
static void set_recorder_cors_headers(httpd_req_t *req)
{
    if (!req) return;
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
}

static esp_err_t send_cjson_resp(httpd_req_t *req, const char *status, cJSON *root)
{
    set_recorder_cors_headers(req);
    if (status) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    char *out = root ? cJSON_PrintUnformatted(root) : NULL;
    if (root) {
        cJSON_Delete(root);
    }
    if (!out) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"OOM\"}", HTTPD_RESP_USE_STRLEN);
    }
    esp_err_t res = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    cJSON_free(out);
    return res;
}

static esp_err_t send_json_err(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        set_recorder_cors_headers(req);
        httpd_resp_set_status(req, status);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
    }
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg ? msg : "Request error");
    return send_cjson_resp(req, status, root);
}

static void url_decode_inplace(char *s)
{
    if (!s) return;
    char *dst = s;
    for (const char *src = s; *src != '\0'; ++src) {
        if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            char hex[3] = {src[1], src[2], '\0'};
            *dst++ = (char)strtol(hex, NULL, 16);
            src += 2;
        } else if (*src == '+') {
            *dst++ = ' ';
        } else {
            *dst++ = *src;
        }
    }
    *dst = '\0';
}

static bool extract_query_file_param(httpd_req_t *req, char *out_name, size_t out_cap)
{
    if (!req || !out_name || out_cap == 0U) return false;
    out_name[0] = '\0';
    char qbuf[160] = {0};
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) != ESP_OK) {
        return false;
    }
    if (httpd_query_key_value(qbuf, "file", out_name, out_cap) != ESP_OK) {
        return false;
    }
    url_decode_inplace(out_name);
    return recorder_storage_is_safe_filename(out_name);
}

static esp_err_t recorder_options_handler(httpd_req_t *req)
{
    set_recorder_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t recorder_index_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, RECORDER_INDEX_HTML, sizeof(RECORDER_INDEX_HTML) - 1);
}

static esp_err_t recorder_state_get_handler(httpd_req_t *req)
{
    rec_storage_status_t st;
    rec_audio_status_t ast;
    recorder_storage_get_status(&st);
    recorder_audio_get_status(&ast);

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "sku", BOARD_SKU_ID);
    cJSON_AddStringToObject(root, "fw_variant", FW_VARIANT_STR);
    cJSON_AddStringToObject(root, "fw_version", FW_VERSION_STR);
    cJSON_AddStringToObject(root, "storage", recorder_storage_tier_str(st.tier));
    cJSON_AddNumberToObject(root, "free_kb", (double)st.free_kb);
    cJSON_AddNumberToObject(root, "total_kb", (double)st.total_kb);
    cJSON_AddBoolToObject(root, "recording", st.recording);
    cJSON_AddStringToObject(root, "active_file", st.active_file);
    cJSON_AddNumberToObject(root, "rec_sec", (double)st.active_sec);
    cJSON_AddNumberToObject(root, "bookmarks_count", (double)st.active_bookmarks_count);
    cJSON_AddBoolToObject(root, "playing", ast.playing);
    cJSON_AddBoolToObject(root, "play_paused", ast.play_paused);
    cJSON_AddStringToObject(root, "play_file", ast.play_file);
    cJSON_AddNumberToObject(root, "play_pos_sec", (double)ast.play_pos_sec);
    cJSON_AddNumberToObject(root, "play_total_sec", (double)ast.play_total_sec);
    cJSON_AddBoolToObject(root, "wifi_active", s_wifi_active);
    cJSON_AddStringToObject(root, "wifi_ip", s_wifi_active ? s_active_ip : "");
    cJSON_AddStringToObject(root, "wifi_ssid", s_wifi_active ? s_active_ssid : "");
    cJSON_AddBoolToObject(root, "is_ap", s_is_ap);
    cJSON_AddStringToObject(root, "mdns_host", "opengnd-recorder.local");
    cJSON_AddNumberToObject(root, "file_count", (double)st.file_count);
    cJSON_AddNumberToObject(root, "battery_pct", (double)s_bat_pct);
    cJSON_AddNumberToObject(root, "battery_mv", (double)s_bat_mv);
    cJSON_AddBoolToObject(root, "charging", s_bat_chg);
    cJSON_AddBoolToObject(root, "low_bat_protect", s_low_bat_protect);
    cJSON_AddBoolToObject(root, "usb_connected", usb_serial_jtag_is_connected());
    cJSON_AddStringToObject(root, "ui_state", recorder_ui_get_state_str());
    cJSON_AddStringToObject(root, "ui_lang", ognd_lang_to_str(recorder_ui_get_lang()));
    return send_cjson_resp(req, "200 OK", root);
}

static esp_err_t recorder_files_get_handler(httpd_req_t *req)
{
    rec_file_info_t *files = (rec_file_info_t *)heap_caps_calloc(
        REC_MAX_FILES, sizeof(rec_file_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!files) {
        files = (rec_file_info_t *)calloc(REC_MAX_FILES, sizeof(rec_file_info_t));
    }
    if (!files) {
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }

    rec_storage_status_t st;
    recorder_storage_get_status(&st);
    size_t cnt = recorder_storage_copy_file_list(files, REC_MAX_FILES);

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        free(files);
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "storage", recorder_storage_tier_str(st.tier));
    cJSON_AddNumberToObject(root, "free_kb", (double)st.free_kb);
    cJSON_AddNumberToObject(root, "total_kb", (double)st.total_kb);
    cJSON_AddBoolToObject(root, "recording", st.recording);
    cJSON_AddStringToObject(root, "wifi_ip", s_wifi_active ? s_active_ip : "");

    cJSON *arr = cJSON_CreateArray();
    if (arr) {
        for (size_t i = 0U; i < cnt; ++i) {
            cJSON *item = cJSON_CreateObject();
            if (!item) continue;
            cJSON_AddStringToObject(item, "name", files[i].name);
            cJSON_AddNumberToObject(item, "size_bytes", (double)files[i].size_bytes);
            cJSON_AddNumberToObject(item, "duration_sec", (double)files[i].duration_sec);
            cJSON *bm_arr = cJSON_CreateArray();
            if (bm_arr) {
                for (uint8_t b = 0U; b < files[i].bookmark_count; ++b) {
                    cJSON_AddItemToArray(bm_arr, cJSON_CreateNumber((double)files[i].bookmarks_sec[b]));
                }
                cJSON_AddItemToObject(item, "bookmarks_sec", bm_arr);
            }
            cJSON_AddStringToObject(item, "format",
                                    (files[i].format == REC_FMT_WAV) ? "wav" : "ognd");
            cJSON_AddBoolToObject(item, "has_transcript", files[i].has_transcript);
            cJSON_AddItemToArray(arr, item);
        }
        cJSON_AddItemToObject(root, "files", arr);
    }

    free(files);
    return send_cjson_resp(req, "200 OK", root);
}

static esp_err_t recorder_download_get_handler(httpd_req_t *req)
{
    char fname[64] = {0};
    if (!extract_query_file_param(req, fname, sizeof(fname))) {
        return send_json_err(req, "400 Bad Request", "Missing or unsafe file parameter");
    }

    rec_storage_status_t st;
    recorder_storage_get_status(&st);
    if (st.recording && strcmp(st.active_file, fname) == 0) {
        return send_json_err(req, "409 Conflict", "Recording in progress; stop recording before download");
    }

    uint32_t wav_total = 0U, data_bytes = 0U, dur_sec = 0U;
    rec_wav_reader_t *reader = recorder_storage_open_wav_stream(fname, &wav_total, &data_bytes, &dur_sec);
    if (!reader) {
        return send_json_err(req, "404 Not Found", "Recording file not found");
    }

    uint8_t *chunk_buf = (uint8_t *)malloc(DOWNLOAD_CHUNK_BYTES);
    if (!chunk_buf) {
        recorder_storage_close_wav_stream(reader);
        return send_json_err(req, "500 Internal Server Error", "OOM");
    }

    /* Emit `.wav` Content-Disposition even when source is `.ognd` IMA-ADPCM */
    char dl_name[64];
    snprintf(dl_name, sizeof(dl_name), "%s", fname);
    char *dot = strrchr(dl_name, '.');
    if (dot) {
        snprintf(dot, sizeof(dl_name) - (size_t)(dot - dl_name), ".wav");
    }
    char disp_hdr[96];
    char dur_hdr[16];
    snprintf(disp_hdr, sizeof(disp_hdr), "attachment; filename=\"%s\"", dl_name);
    snprintf(dur_hdr, sizeof(dur_hdr), "%lu", (unsigned long)dur_sec);

    set_recorder_cors_headers(req);
    httpd_resp_set_type(req, "audio/wav");
    httpd_resp_set_hdr(req, "Content-Disposition", disp_hdr);
    httpd_resp_set_hdr(req, "X-Audio-Duration-Sec", dur_hdr);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    uint8_t wav_hdr[REC_WAV_HEADER_BYTES];
    recorder_storage_build_wav_header(reader, wav_hdr);
    esp_err_t err = httpd_resp_send_chunk(req, (const char *)wav_hdr, sizeof(wav_hdr));

    while (err == ESP_OK) {
        int rd = recorder_storage_read_wav_pcm_bytes(reader, chunk_buf, DOWNLOAD_CHUNK_BYTES);
        if (rd < 0) {
            err = ESP_FAIL;
            break;
        }
        if (rd == 0) {
            break;
        }
        err = httpd_resp_send_chunk(req, (const char *)chunk_buf, (ssize_t)rd);
    }

    free(chunk_buf);
    recorder_storage_close_wav_stream(reader);

    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    return err;
}

static esp_err_t recorder_delete_handler(httpd_req_t *req)
{
    char fname[64] = {0};
    if (!extract_query_file_param(req, fname, sizeof(fname))) {
        return send_json_err(req, "400 Bad Request", "Missing or unsafe file parameter");
    }

    rec_audio_status_t ast;
    recorder_audio_get_status(&ast);
    if (ast.playing && strcmp(ast.play_file, fname) == 0) {
        recorder_audio_stop_playback();
    }

    esp_err_t err = recorder_storage_delete_file(fname);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_json_err(req, "409 Conflict", "Cannot delete an active recording");
    }
    if (err != ESP_OK) {
        return send_json_err(req, "404 Not Found", "Recording not found");
    }
    recorder_ui_mark_dirty();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "deleted", fname);
    return send_cjson_resp(req, "200 OK", root);
}

static void delayed_wifi_off_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(400));
    (void)wifi_sync_set(false, true);
    recorder_ui_mark_dirty();
    vTaskDelete(NULL);
}

static esp_err_t recorder_wifi_post_handler(httpd_req_t *req)
{
    bool target_enable = !s_wifi_active;
    if (req->content_len > 0 && req->content_len <= 512) {
        char *body = (char *)calloc(1, req->content_len + 1U);
        if (body) {
            size_t got = 0U;
            while (got < req->content_len) {
                int r = httpd_req_recv(req, body + got, req->content_len - got);
                if (r <= 0) {
                    if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
                    break;
                }
                got += (size_t)r;
            }
            cJSON *json = cJSON_ParseWithLength(body, got);
            free(body);
            if (json) {
                const cJSON *en = cJSON_GetObjectItemCaseSensitive(json, "enabled");
                if (cJSON_IsBool(en)) {
                    target_enable = cJSON_IsTrue(en);
                }
                cJSON_Delete(json);
            }
        }
    }

    if (target_enable) {
        esp_err_t err = wifi_sync_set(true, true);
        if (err == ESP_ERR_INVALID_STATE) {
            return send_json_err(req, "409 Conflict", "Cannot enable Wi-Fi while recording");
        }
        recorder_ui_mark_dirty();
        cJSON *root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddBoolToObject(root, "wifi_active", s_wifi_active);
        cJSON_AddStringToObject(root, "wifi_ip", s_active_ip);
        return send_cjson_resp(req, "200 OK", root);
    }

    /* Send HTTP ACK first, then stop Wi-Fi 400ms later so TCP client receives response */
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "wifi_active", false);
    cJSON_AddStringToObject(root, "status", "sleeping");
    esp_err_t res = send_cjson_resp(req, "200 OK", root);
    (void)xTaskCreate(delayed_wifi_off_task, "pn_wifi_off", 3072, NULL, 4, NULL);
    return res;
}

static esp_err_t recorder_raw_get_handler(httpd_req_t *req)
{
    char fname[64] = {0};
    if (!extract_query_file_param(req, fname, sizeof(fname))) {
        return send_json_err(req, "400 Bad Request", "Missing or unsafe file parameter");
    }
    char path[128] = {0};
    uint32_t sz = 0U;
    if (!recorder_storage_resolve_raw_path(fname, path, sizeof(path), &sz)) {
        return send_json_err(req, "404 Not Found", "Recording not found or busy");
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) return send_json_err(req, "500 Internal Server Error", "Failed opening file");

    wifi_ps_type_t prev_ps = WIFI_PS_MIN_MODEM;
    bool boosted = (esp_wifi_get_ps(&prev_ps) == ESP_OK && prev_ps != WIFI_PS_NONE);
    if (boosted) (void)esp_wifi_set_ps(WIFI_PS_NONE);

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    uint8_t *buf = (uint8_t *)malloc(DOWNLOAD_CHUNK_BYTES);
    esp_err_t err = ESP_OK;
    if (!buf) {
        err = ESP_ERR_NO_MEM;
    } else {
        while (true) {
            size_t n = fread(buf, 1, DOWNLOAD_CHUNK_BYTES, fp);
            if (n == 0U) break;
            if (httpd_resp_send_chunk(req, (const char *)buf, (ssize_t)n) != ESP_OK) {
                err = ESP_FAIL;
                break;
            }
        }
        free(buf);
    }
    fclose(fp);
    if (boosted) (void)esp_wifi_set_ps(prev_ps);
    if (err != ESP_OK) return err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t recorder_transcript_get_handler(httpd_req_t *req)
{
    char fname[64] = {0};
    if (!extract_query_file_param(req, fname, sizeof(fname))) {
        return send_json_err(req, "400 Bad Request", "Missing or unsafe file parameter");
    }
    char *txt = recorder_storage_read_transcript_alloc(fname);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "file", fname);
    cJSON_AddBoolToObject(root, "has_transcript", txt != NULL);
    cJSON_AddStringToObject(root, "text", txt ? txt : "");
    free(txt);
    return send_cjson_resp(req, "200 OK", root);
}

static esp_err_t recorder_asr_config_get_handler(httpd_req_t *req)
{
    cJSON *root = recorder_asr_get_config_json();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_cjson_resp(req, "200 OK", root);
}

static esp_err_t recorder_asr_config_post_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 2048) {
        return send_json_err(req, "400 Bad Request", "Invalid JSON body size");
    }
    char *body = (char *)calloc(1, req->content_len + 1U);
    if (!body) return send_json_err(req, "500 Internal Server Error", "OOM");
    size_t got = 0U;
    while (got < (size_t)req->content_len) {
        int r = httpd_req_recv(req, body + got, (size_t)req->content_len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            break;
        }
        got += (size_t)r;
    }
    cJSON *json = cJSON_ParseWithLength(body, got);
    free(body);
    if (!json) return send_json_err(req, "400 Bad Request", "Invalid JSON");
    esp_err_t err = recorder_asr_apply_config_json(json);
    cJSON_Delete(json);
    if (err != ESP_OK) return send_json_err(req, "400 Bad Request", "Failed applying ASR config");
    cJSON *root = recorder_asr_get_config_json();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_cjson_resp(req, "200 OK", root);
}

static void action_toggle_record(void);
static void action_add_bookmark(void);

static esp_err_t recorder_control_post_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 512) {
        return send_json_err(req, "400 Bad Request", "Invalid body");
    }
    char *body = (char *)calloc(1, req->content_len + 1U);
    if (!body) return send_json_err(req, "500 Internal Server Error", "OOM");
    int r = httpd_req_recv(req, body, req->content_len);
    cJSON *json = (r > 0) ? cJSON_ParseWithLength(body, (size_t)r) : NULL;
    free(body);
    if (!json) return send_json_err(req, "400 Bad Request", "Invalid JSON");

    const cJSON *ja = cJSON_GetObjectItemCaseSensitive(json, "action");
    const char *act = (cJSON_IsString(ja) && ja->valuestring) ? ja->valuestring : "";
    rec_storage_status_t st;
    recorder_storage_get_status(&st);

    if (strcmp(act, "start") == 0 && !st.recording) {
        action_toggle_record();
    } else if (strcmp(act, "stop") == 0 && st.recording) {
        action_toggle_record();
    } else if (strcmp(act, "bookmark") == 0 && st.recording) {
        action_add_bookmark();
    } else if (strcmp(act, "fx") == 0) {
        recorder_ui_cycle_visual_mode(1);
    }
    cJSON_Delete(json);
    recorder_storage_get_status(&st);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "recording", st.recording);
    cJSON_AddStringToObject(root, "visual_mode", recorder_ui_get_visual_mode_str());
    return send_cjson_resp(req, "200 OK", root);
}

static void register_recorder_httpd_routes(httpd_handle_t srv)
{
    if (!srv) return;
    /* Override WebOTA default GET / and OPTIONS wildcard so DELETE preflight works */
    (void)httpd_unregister_uri_handler(srv, "/", HTTP_GET);
    (void)httpd_unregister_uri_handler(srv, "/api/*", HTTP_OPTIONS);

    const httpd_uri_t routes[] = {
        {.uri = "/",                         .method = HTTP_GET,     .handler = recorder_index_get_handler,      .user_ctx = NULL},
        {.uri = "/api/state",                .method = HTTP_GET,     .handler = recorder_state_get_handler,      .user_ctx = NULL},
        {.uri = "/api/v1/recorder/files",    .method = HTTP_GET,     .handler = recorder_files_get_handler,      .user_ctx = NULL},
        {.uri = "/api/v1/recorder/download", .method = HTTP_GET,     .handler = recorder_download_get_handler,   .user_ctx = NULL},
        {.uri = "/api/v1/recorder/raw",      .method = HTTP_GET,     .handler = recorder_raw_get_handler,        .user_ctx = NULL},
        {.uri = "/api/v1/recorder/transcript",.method = HTTP_GET,    .handler = recorder_transcript_get_handler, .user_ctx = NULL},
        {.uri = "/api/v1/recorder/asr/config",.method = HTTP_GET,    .handler = recorder_asr_config_get_handler, .user_ctx = NULL},
        {.uri = "/api/v1/recorder/asr/config",.method = HTTP_POST,   .handler = recorder_asr_config_post_handler,.user_ctx = NULL},
        {.uri = "/api/v1/recorder/control",  .method = HTTP_POST,    .handler = recorder_control_post_handler,   .user_ctx = NULL},
        {.uri = "/api/v1/recorder/delete",   .method = HTTP_DELETE,  .handler = recorder_delete_handler,         .user_ctx = NULL},
        {.uri = "/api/v1/recorder/wifi",     .method = HTTP_POST,    .handler = recorder_wifi_post_handler,      .user_ctx = NULL},
        {.uri = "/api/*",                    .method = HTTP_OPTIONS, .handler = recorder_options_handler,        .user_ctx = NULL},
    };
    for (size_t i = 0U; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        esp_err_t err = httpd_register_uri_handler(srv, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Register route %s returned %s", routes[i].uri, esp_err_to_name(err));
        }
    }
}

/* -------------------------------------------------------------------------
 * UI Action Callbacks & Battery UVLO Guard (< 3.32V Safe Flush)
 * ------------------------------------------------------------------------- */
static void action_toggle_record(void)
{
    rec_storage_status_t st;
    recorder_storage_get_status(&st);

    if (st.recording) {
        safe_stop_recording_and_notify(NULL);
        return;
    }

    if (s_low_bat_protect) {
        ognd_lang_t lang = recorder_ui_get_lang();
        recorder_ui_show_toast(
            ognd_i18n_pick(lang, "Low Battery (<3.32V) · Charge First", "电量过低 (<3.32V) · 请先充电", "電量過低 (<3.32V) · 請先充電"),
            3000U);
        return;
    }

    /* Smart Wi-Fi rule: keep Wi-Fi ON only if Live ASR is enabled & battery >= 20% */
    bool keep_wifi_for_asr = recorder_asr_should_keep_wifi() && (s_bat_chg || s_bat_pct >= 20);
    if (keep_wifi_for_asr) {
        if (!s_wifi_active) {
            (void)wifi_sync_set(true, false);
        }
    } else if (s_wifi_active) {
        (void)wifi_sync_set(false, false);
    }
    recorder_asr_set_runtime_allow(s_wifi_active && !s_is_ap, s_bat_chg || s_bat_pct >= 20);

    char fname[48] = {0};
    esp_err_t err = recorder_audio_start_record(fname, sizeof(fname));
    if (err != ESP_OK) {
        ognd_lang_t lang = recorder_ui_get_lang();
        recorder_ui_show_toast(
            ognd_i18n_pick(lang, "Storage full or unavailable", "存储空间不足或不可用", "儲存空間不足或無法使用"),
            3000U);
    } else {
        recorder_ui_open_list(false);
        recorder_ui_wake_backlight();
    }
    recorder_ui_mark_dirty();
}

static void action_add_bookmark(void)
{
    uint32_t sec = 0U;
    uint8_t cnt = 0U;
    if (recorder_storage_add_bookmark(&sec, &cnt) == ESP_OK) {
        recorder_ui_mark_dirty();
    }
}

static void action_toggle_wifi(void)
{
    rec_storage_status_t st;
    recorder_storage_get_status(&st);
    if (st.recording) return;
    (void)wifi_sync_set(!s_wifi_active, true);
    recorder_ui_mark_dirty();
}

static void action_start_playback(const char *filename)
{
    if (!filename || !filename[0]) return;
    esp_err_t err = recorder_audio_start_playback(filename);
    if (err != ESP_OK) {
        ognd_lang_t lang = recorder_ui_get_lang();
        recorder_ui_show_toast(
            ognd_i18n_pick(lang, "Cannot play recording", "无法播放该录音文件", "無法播放此錄音檔案"),
            2500U);
    }
    recorder_ui_mark_dirty();
}

static void action_stop_playback(void)
{
    recorder_audio_stop_playback();
    recorder_ui_mark_dirty();
}

static void action_toggle_pause(void)
{
    recorder_audio_toggle_pause();
    recorder_ui_mark_dirty();
}

static void action_seek_delta(int delta_sec)
{
    recorder_audio_seek_delta(delta_sec);
    recorder_ui_mark_dirty();
}

static void action_seek_abs(uint32_t target_sec)
{
    recorder_audio_seek_abs(target_sec);
    recorder_ui_mark_dirty();
}

static void action_jump_next_bookmark(void)
{
    (void)recorder_audio_jump_next_bookmark();
    recorder_ui_mark_dirty();
}

static void action_delete_file(const char *filename)
{
    if (!filename || !filename[0]) return;
    if (recorder_storage_delete_file(filename) == ESP_OK) {
        ognd_lang_t lang = recorder_ui_get_lang();
        recorder_ui_show_toast(
            ognd_i18n_pick(lang, "Recording deleted", "已删除录音", "已刪除錄音"),
            2000U);
    }
    recorder_ui_mark_dirty();
}

static void init_battery_cali(void)
{
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = (adc_channel_t)BOARD_BAT_ADC_CHANNEL,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cfg, &s_bat_cali) != ESP_OK) {
        s_bat_cali = NULL;
    }
#endif
}

static int vbat_mv_to_pct(int mv)
{
    if (mv <= 3300) return 0;
    if (mv >= 4180) return 100;
    if (mv < 3500) return ((mv - 3300) * 15) / 200;
    if (mv < 3700) return 15 + ((mv - 3500) * 30) / 200;
    if (mv < 3850) return 45 + ((mv - 3700) * 25) / 150;
    if (mv < 4050) return 70 + ((mv - 3850) * 20) / 200;
    return 90 + ((mv - 4050) * 10) / 130;
}

static void poll_battery_1hz(void)
{
    adc_oneshot_unit_handle_t adc1 = opengnd_lcd_hil_get_adc1_handle();
    if (!adc1) return;

    int sum_raw = 0;
    int valid_cnt = 0;
    for (int i = 0; i < 8; ++i) {
        int val = 0;
        if (adc_oneshot_read(adc1, (adc_channel_t)BOARD_BAT_ADC_CHANNEL, &val) == ESP_OK) {
            sum_raw += val;
            valid_cnt++;
        }
    }
    if (valid_cnt == 0) return;

    int avg_raw = sum_raw / valid_cnt;
    int pin_mv = 0;
    if (s_bat_cali && adc_cali_raw_to_voltage(s_bat_cali, avg_raw, &pin_mv) == ESP_OK) {
        /* calibrated pin voltage */
    } else {
        pin_mv = (avg_raw * 3300) / 4095;
    }

    int vbat_mv = (pin_mv * BOARD_BAT_DIVIDER_RATIO_NUM) / BOARD_BAT_DIVIDER_RATIO_DEN;
    bool charging = (BOARD_BAT_CHG_STAT_PIN != BOARD_PIN_NC) &&
                    (gpio_get_level((gpio_num_t)BOARD_BAT_CHG_STAT_PIN) == BOARD_BAT_CHG_ACTIVE_LEVEL);

    s_bat_mv = vbat_mv;
    s_bat_pct = vbat_mv_to_pct(vbat_mv);
    s_bat_chg = charging;
    recorder_asr_set_runtime_allow(s_wifi_active && !s_is_ap, charging || s_bat_pct >= 20);

    /* Pre-UVLO Safety: flush & finalize active WAV/OGND BEFORE opengnd_board_power cuts 0V */
    if (!charging && vbat_mv >= 2500 && vbat_mv < 3320) {
        if (s_low_bat_streak < UINT8_MAX) {
            s_low_bat_streak++;
        }
        if (s_low_bat_streak >= 2U) {
            rec_storage_status_t st;
            recorder_storage_get_status(&st);
            if (st.recording) {
                ESP_LOGW(TAG, "Low battery (%d mV < 3320 mV) during recording -> flushing WAV/OGND safely first!",
                         vbat_mv);
                ognd_lang_t lang = recorder_ui_get_lang();
                safe_stop_recording_and_notify(
                    ognd_i18n_pick(lang,
                                   "Low Battery (<3.32V) · Saved safely",
                                   "低电量 (<3.32V) · 已提前安全存盘",
                                   "低電量 (<3.32V) · 已提前安全存檔"));
                recorder_ui_wake_backlight();
                recorder_ui_set_battery_info(s_bat_mv, s_bat_pct, charging, true);
                recorder_ui_render();
            }
            if (!s_low_bat_protect) {
                s_low_bat_protect = true;
                recorder_audio_stop_playback();
            }
            opengnd_power_report_vbat_mv(vbat_mv, charging);
        }
    } else {
        if (charging || vbat_mv >= 3400) {
            s_low_bat_streak = 0U;
            s_low_bat_protect = false;
        }
        opengnd_power_report_vbat_mv(vbat_mv, charging);
    }

    recorder_ui_set_battery_info(s_bat_mv, s_bat_pct, charging, s_low_bat_protect);
}

/* -------------------------------------------------------------------------
 * HIL Action Dispatcher (`@@HIL:ACTION:...@@`)
 * ------------------------------------------------------------------------- */
static bool on_hil_action(const char *action_name, char *out_ui_state, size_t out_len, void *ctx)
{
    (void)ctx;
    if (!action_name) return false;

    if (strcmp(action_name, "SIM_REC_START") == 0) {
        rec_storage_status_t st;
        recorder_storage_get_status(&st);
        if (!st.recording) action_toggle_record();
    } else if (strcmp(action_name, "SIM_REC_STOP") == 0) {
        safe_stop_recording_and_notify(NULL);
    } else if (strcmp(action_name, "SIM_BOOKMARK") == 0) {
        action_add_bookmark();
    } else if (strcmp(action_name, "SIM_LIST") == 0) {
        recorder_ui_open_list(true);
    } else if (strcmp(action_name, "SIM_HOME") == 0) {
        recorder_audio_stop_playback();
        recorder_ui_open_list(false);
    } else if (strcmp(action_name, "SIM_WIFI_TOGGLE") == 0) {
        action_toggle_wifi();
    } else if (strncmp(action_name, "SIM_SET_LANG:", 13) == 0) {
        (void)opengnd_fw_switcher_set_lang(ognd_lang_from_str(action_name + 13), true);
    }

    s_switcher_dirty = false;
    (void)recorder_ui_take_dirty();
    recorder_ui_render();
    snprintf(out_ui_state, out_len, "%s", recorder_ui_get_state_str());
    return true;
}

/* -------------------------------------------------------------------------
 * Application Main Entrypoint
 * ------------------------------------------------------------------------- */
void app_main(void)
{
    /* 0. Mandatory First Call: Early-Boot Physical Rescue Window (`SW3` IO48) */
    if (opengnd_early_boot_rescue_check() == OPENGND_RESCUE_SAFE_WEBOTA) {
        ESP_ERROR_CHECK(opengnd_webota_enter_safe_mode("offline-recorder-safe-mode", FW_VERSION_STR));
        return;
    }

    ESP_LOGI(TAG, "Booting %s · PocketNote v%s", BOARD_MODEL_NAME, FW_VERSION_STR);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* 1. Init Wi-Fi Netif Stack (RF stays OFF unless USB plugged in or user taps Wi-Fi Sync) */
    init_wifi_stack_once();

    /* 2. Init NV3031A LCD (shared IO9 RST), PSRAM FB, I2C1, ADC1, and USB HIL */
    const opengnd_lcd_hil_config_t hil_cfg = {
        .fw_variant = FW_VARIANT_STR,
        .fw_version = FW_VERSION_STR,
        .skip_direct_env_read = true,
        .shared_adc1_handle = NULL,
        .on_action = on_hil_action,
        .action_user_ctx = NULL,
    };
    ESP_ERROR_CHECK(opengnd_lcd_hil_init(&hil_cfg));
    init_battery_cali();

    /* 3. Init Backlight LEDC PWM, Dual-Tier Storage, Touch & Audio Engine */
    recorder_ui_init();
    (void)recorder_storage_init();
    (void)recorder_asr_init();
    (void)recorder_touch_init();
    (void)recorder_audio_init();

    const rec_ui_actions_t ui_actions = {
        .on_toggle_record = action_toggle_record,
        .on_add_bookmark = action_add_bookmark,
        .on_toggle_wifi = action_toggle_wifi,
        .on_start_playback = action_start_playback,
        .on_stop_playback = action_stop_playback,
        .on_toggle_pause = action_toggle_pause,
        .on_seek_delta = action_seek_delta,
        .on_seek_abs = action_seek_abs,
        .on_jump_next_bookmark = action_jump_next_bookmark,
        .on_delete_file = action_delete_file,
    };
    recorder_ui_set_actions(&ui_actions);

    /* 4. Start WebOTA + Mount PocketNote Local File Center & REST API */
    const opengnd_webota_config_t ota_cfg = {
        .fw_variant = FW_VARIANT_STR,
        .fw_version = FW_VERSION_STR,
        .mdns_hostname = MDNS_HOSTNAME_STR,
        .http_port = 80,
        .on_config_save = on_webota_config_saved,
    };
    ESP_ERROR_CHECK(opengnd_webota_start(&ota_cfg));
    httpd_handle_t srv = opengnd_webota_get_httpd_handle();
    register_recorder_httpd_routes(srv);
    ESP_ERROR_CHECK(opengnd_lcd_hil_register_httpd(srv));

    /* 5. Init Physical Controls (disable on-device firmware switcher; manage versions via OpenGND Hub) */
    const opengnd_fw_switcher_config_t sw_cfg = {
        .fw_variant = FW_VARIANT_STR,
        .fw_version = FW_VERSION_STR,
        .fill_rect = sw_fill_rect,
        .rect_border = sw_rect_border,
        .draw_text = sw_draw_text,
        .flush = sw_flush,
        .mark_dirty = sw_mark_dirty,
        .on_menu_toggled = sw_on_menu_toggled,
        .on_knob_falling_closed = NULL,
        .on_lang_changed = sw_on_lang_changed,
        .app_manages_settings = true,
    };
    ESP_ERROR_CHECK(opengnd_fw_switcher_init(&sw_cfg));
    recorder_ui_set_lang(opengnd_fw_switcher_get_lang());
    opengnd_webota_mark_app_valid();

    /* 6. Initial Battery Poll + On-Demand USB Wi-Fi Startup Check */
    poll_battery_1hz();
    vTaskDelay(pdMS_TO_TICKS(120)); /* brief window for USB_SERIAL_JTAG host enumeration */
    s_prev_usb_conn = usb_serial_jtag_is_connected();
    if (s_prev_usb_conn || s_bat_chg) {
        (void)wifi_sync_set(true, false);
    } else {
        sync_network_ui_and_switcher();
    }

    s_switcher_dirty = false;
    (void)recorder_ui_take_dirty();
    recorder_ui_render();

    uint32_t sub_ticks_5ms = 0U;

    for (;;) {
        opengnd_fw_input_events_t ev = {0};
        opengnd_fw_switcher_poll_5ms(&ev);

        if (ev.encoder_delta != 0) {
            recorder_ui_on_knob_rotate(ev.encoder_delta);
        }
        if (ev.knob_short) {
            recorder_ui_on_knob_short();
        }
        if (ev.return_short) {
            recorder_ui_on_return_short();
        }

        if ((sub_ticks_5ms % 4U) == 0U) { /* 20ms Touch & 15s Backlight Dimmer */
            recorder_ui_tick_20ms(!opengnd_fw_switcher_is_open());
        }

        /* 100ms live UI refresh while recording/playing, plus auto-full-stop check */
        if ((sub_ticks_5ms % 20U) == 0U) {
            if (recorder_storage_consume_full_stop_flag()) {
                char saved[48] = {0};
                uint32_t dur = 0U;
                (void)recorder_audio_stop_record(saved, sizeof(saved), &dur);
                recorder_ui_wake_backlight();
                ognd_lang_t lang = recorder_ui_get_lang();
                recorder_ui_show_toast(
                    ognd_i18n_pick(lang,
                                   "Flash Capsule Full · Saved",
                                   "闪念胶囊已满 · 已安全保存",
                                   "快閃膠囊已滿 · 已安全儲存"),
                    4000U);
            }
            rec_storage_status_t st;
            rec_audio_status_t ast;
            recorder_storage_get_status(&st);
            recorder_audio_get_status(&ast);
            if (st.recording || ast.playing) {
                recorder_ui_mark_dirty();
            }
        }

        sub_ticks_5ms++;

        if ((sub_ticks_5ms % 100U) == 0U) { /* 500ms: STA timeout & USB plug-in check */
            wifi_poll_sta_timeout();

            bool usb_now = usb_serial_jtag_is_connected();
            if (usb_now && !s_prev_usb_conn) {
                s_user_slept_wifi_on_usb = false;
                rec_storage_status_t st;
                recorder_storage_get_status(&st);
                if (!st.recording && !s_wifi_active) {
                    (void)wifi_sync_set(true, false);
                }
            } else if (!usb_now) {
                s_user_slept_wifi_on_usb = false;
            }
            s_prev_usb_conn = usb_now;
        }

        if ((sub_ticks_5ms % 200U) == 0U) { /* 1.0s: Battery ADC & pre-UVLO guard */
            poll_battery_1hz();
        }

        if ((sub_ticks_5ms % 600U) == 0U) { /* 3.0s: Idle TF card hotplug probe */
            rec_storage_tier_t prev_tier;
            rec_storage_status_t st;
            recorder_storage_get_status(&st);
            prev_tier = st.tier;
            recorder_storage_probe_hotplug();
            recorder_storage_get_status(&st);
            if (st.tier != prev_tier) {
                ognd_lang_t lang = recorder_ui_get_lang();
                recorder_ui_show_toast(
                    (st.tier == REC_STORAGE_SDCARD)
                        ? ognd_i18n_pick(lang, "TF Card Detected · WAV Mode", "检测到 TF 卡 · 已切换 WAV 存储", "偵測到 TF 卡 · 已切換 WAV 儲存")
                        : ognd_i18n_pick(lang, "TF Card Removed · Flash Mode", "TF 卡已移除 · 已切回内置闪念", "TF 卡已移除 · 已切回內建儲存"),
                    3000U);
            }
        }

        if (opengnd_fw_switcher_is_open()) {
            (void)recorder_ui_take_dirty();
            if (s_switcher_dirty) {
                s_switcher_dirty = false;
                recorder_ui_render();
            }
        } else if (recorder_ui_take_dirty() || s_switcher_dirty) {
            s_switcher_dirty = false;
            recorder_ui_render();
        }

        vTaskDelay(pdMS_TO_TICKS(5));
    }
}
