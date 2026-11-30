/** Authenticated, encrypted LAN transport for Desktop intercom. SPDX-License-Identifier: Apache-2.0 */
#include "convoai_local_lan.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "convoai_cloud.h"
#include "convoai_config.h"
#include "convoai_local_talk.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/base64.h"
#include "psa/crypto.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

#define LOCAL_LAN_NVS_NAMESPACE "ognd_cfg"
#define LOCAL_LAN_NVS_KEY       "ca_local_lan"
#define LAN_KEY_SIZE            32U
#define LAN_CHALLENGE_BYTES      16U
#define LAN_NONCE_SIZE          12U
#define LAN_TAG_SIZE            16U
#define LAN_BODY_LIMIT          4096U
#define LAN_REPLY_LIMIT         2048U
/* Exact replay set. Rotate the boot challenge before reusing a full set. */
#define NONCE_SLOTS             4096U
#define NONCE_LIMIT             ((NONCE_SLOTS * 3U) / 4U)

typedef struct {
    bool used;
    unsigned char nonce[LAN_NONCE_SIZE];
} replay_slot_t;

static const char request_aad_prefix[] = "ognd-local-intercom-v1/request";
static const char response_aad_prefix[] = "ognd-local-intercom-v1/response";
static SemaphoreHandle_t s_lan_lock;
static atomic_bool s_key_ready;
static unsigned char s_key[LAN_KEY_SIZE];
static psa_key_id_t s_key_id;
static char s_challenge[CONVOAI_LAN_CHALLENGE_STR_SIZE];
static replay_slot_t *s_replays;
static size_t s_replay_count;

static void hex_encode(const unsigned char *bytes, size_t size, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < size; ++i) {
        out[i * 2U] = hex[bytes[i] >> 4U];
        out[i * 2U + 1U] = hex[bytes[i] & 15U];
    }
    out[size * 2U] = '\0';
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool hex_decode(const char *text, unsigned char *out, size_t size)
{
    if (!text || strlen(text) != size * 2U) return false;
    for (size_t i = 0; i < size; ++i) {
        const int high = hex_nibble(text[i * 2U]);
        const int low = hex_nibble(text[i * 2U + 1U]);
        if (high < 0 || low < 0) return false;
        out[i] = (unsigned char)((high << 4) | low);
    }
    return true;
}

static void rotate_challenge(void)
{
    unsigned char challenge[LAN_CHALLENGE_BYTES];
    esp_fill_random(challenge, sizeof(challenge));
    hex_encode(challenge, sizeof(challenge), s_challenge);
    memset(s_replays, 0, NONCE_SLOTS * sizeof(*s_replays));
    s_replay_count = 0U;
}

static bool import_key(const unsigned char key[LAN_KEY_SIZE], psa_key_id_t *key_id)
{
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attributes, PSA_ALG_GCM);
    const psa_status_t result = psa_import_key(&attributes, key, LAN_KEY_SIZE, key_id);
    psa_reset_key_attributes(&attributes);
    return result == PSA_SUCCESS;
}

void convoai_local_lan_init(void)
{
    s_lan_lock = xSemaphoreCreateMutex();
    s_replays = heap_caps_calloc(NONCE_SLOTS, sizeof(*s_replays), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_lan_lock || !s_replays || psa_crypto_init() != PSA_SUCCESS) return;

    rotate_challenge();
    nvs_handle_t nvs;
    if (nvs_open(LOCAL_LAN_NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        size_t size = sizeof(s_key);
        const esp_err_t result = nvs_get_blob(nvs, LOCAL_LAN_NVS_KEY, s_key, &size);
        nvs_close(nvs);
        if (result == ESP_OK && size == sizeof(s_key) && import_key(s_key, &s_key_id)) {
            atomic_store(&s_key_ready, true);
        }
    }
}

bool convoai_local_lan_key_ready(void)
{
    return atomic_load(&s_key_ready);
}

void convoai_local_lan_challenge(char out[CONVOAI_LAN_CHALLENGE_STR_SIZE])
{
    out[0] = '\0';
    if (!s_lan_lock) return;
    xSemaphoreTake(s_lan_lock, portMAX_DELAY);
    memcpy(out, s_challenge, sizeof(s_challenge));
    xSemaphoreGive(s_lan_lock);
}

bool convoai_local_lan_provision_usb(const char *encoded)
{
    if (!encoded || !s_lan_lock || !s_replays) return false;
    unsigned char payload[192];
    size_t payload_len = 0U;
    if (mbedtls_base64_decode(payload, sizeof(payload) - 1U, &payload_len,
                              (const unsigned char *)encoded, strlen(encoded)) != 0) {
        mbedtls_platform_zeroize(payload, sizeof(payload));
        return false;
    }
    payload[payload_len] = '\0';
    cJSON *json = cJSON_ParseWithLengthOpts((const char *)payload, payload_len + 1U, NULL, true);
    mbedtls_platform_zeroize(payload, sizeof(payload));

    const char *mac = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "device_mac"));
    const cJSON *key_value = cJSON_GetObjectItemCaseSensitive(json, "key");
    char *key_text = cJSON_IsString(key_value) ? key_value->valuestring : NULL;
    unsigned char raw_key[LAN_KEY_SIZE] = {0};
    char actual_mac[18];
    convoai_format_device_mac_colon(actual_mac, sizeof(actual_mac));
    bool ok = mac && strcasecmp(mac, actual_mac) == 0 && hex_decode(key_text, raw_key, sizeof(raw_key));
    if (key_text) mbedtls_platform_zeroize(key_text, strlen(key_text));
    cJSON_Delete(json);

    if (ok) {
        xSemaphoreTake(s_lan_lock, portMAX_DELAY);
        const bool same = convoai_local_lan_key_ready() && memcmp(raw_key, s_key, sizeof(s_key)) == 0;
        if (!same) {
            psa_key_id_t new_key = PSA_KEY_ID_NULL;
            nvs_handle_t nvs;
            esp_err_t result = import_key(raw_key, &new_key)
                ? nvs_open(LOCAL_LAN_NVS_NAMESPACE, NVS_READWRITE, &nvs) : ESP_FAIL;
            if (result == ESP_OK) {
                result = nvs_set_blob(nvs, LOCAL_LAN_NVS_KEY, raw_key, sizeof(raw_key));
                if (result == ESP_OK) result = nvs_commit(nvs);
                nvs_close(nvs);
            }
            ok = result == ESP_OK;
            if (ok) {
                if (convoai_local_lan_key_ready()) (void)psa_destroy_key(s_key_id);
                s_key_id = new_key;
                memcpy(s_key, raw_key, sizeof(s_key));
                rotate_challenge();
                atomic_store(&s_key_ready, true);
                convoai_local_talk_lan_key_changed();
            } else if (new_key != PSA_KEY_ID_NULL) {
                (void)psa_destroy_key(new_key);
            }
        }
        xSemaphoreGive(s_lan_lock);
    }
    mbedtls_platform_zeroize(raw_key, sizeof(raw_key));
    return ok;
}

static replay_slot_t *replay_slot(const unsigned char nonce[LAN_NONCE_SIZE])
{
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < LAN_NONCE_SIZE; ++i) hash = (hash ^ nonce[i]) * 16777619U;
    size_t slot = hash & (NONCE_SLOTS - 1U);
    while (s_replays[slot].used && memcmp(nonce, s_replays[slot].nonce, LAN_NONCE_SIZE) != 0) {
        slot = (slot + 1U) & (NONCE_SLOTS - 1U);
    }
    return &s_replays[slot];
}

static char *seal_reply(const char *request_nonce_hex, const char *reply)
{
    unsigned char nonce[LAN_NONCE_SIZE];
    esp_fill_random(nonce, sizeof(nonce));
    char nonce_hex[LAN_NONCE_SIZE * 2U + 1U];
    hex_encode(nonce, sizeof(nonce), nonce_hex);
    char aad[sizeof(response_aad_prefix) + LAN_NONCE_SIZE * 2U];
    snprintf(aad, sizeof(aad), "%s%s", response_aad_prefix, request_nonce_hex);

    const size_t reply_len = strlen(reply);
    const size_t cipher_len = reply_len + LAN_TAG_SIZE;
    unsigned char *cipher = malloc(cipher_len);
    const size_t envelope_len = 4U * ((cipher_len + 2U) / 3U) + 64U;
    char *envelope = malloc(envelope_len);
    size_t output_len = 0U;
    if (!cipher || !envelope ||
        psa_aead_encrypt(s_key_id, PSA_ALG_GCM, nonce, sizeof(nonce),
                         (const unsigned char *)aad, strlen(aad), (const unsigned char *)reply, reply_len,
                         cipher, cipher_len, &output_len) != PSA_SUCCESS || output_len != cipher_len) {
        free(cipher);
        free(envelope);
        return NULL;
    }
    const int prefix = snprintf(envelope, envelope_len, "{\"nonce\":\"%s\",\"data\":\"", nonce_hex);
    size_t encoded_len = 0U;
    if (mbedtls_base64_encode((unsigned char *)envelope + prefix, envelope_len - (size_t)prefix - 3U,
                              &encoded_len, cipher, cipher_len) != 0) {
        free(envelope);
        envelope = NULL;
    } else {
        memcpy(envelope + prefix + encoded_len, "\"}", 3U);
    }
    free(cipher);
    return envelope;
}

static char *process_envelope(const cJSON *request, bool *authorized)
{
    *authorized = false;
    const char *nonce_hex = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(request, "nonce"));
    const char *data = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(request, "data"));
    unsigned char nonce[LAN_NONCE_SIZE];
    if (!hex_decode(nonce_hex, nonce, sizeof(nonce)) || !data) return NULL;

    const size_t data_len = strlen(data);
    const size_t capacity = (data_len / 4U) * 3U;
    if (capacity <= LAN_TAG_SIZE || capacity > LAN_BODY_LIMIT) return NULL;
    unsigned char *cipher = malloc(capacity);
    if (!cipher) return NULL;
    size_t decoded_len = 0U;
    if (mbedtls_base64_decode(cipher, capacity, &decoded_len, (const unsigned char *)data, data_len) != 0
        || decoded_len <= LAN_TAG_SIZE) {
        free(cipher);
        return NULL;
    }
    const size_t payload_len = decoded_len - LAN_TAG_SIZE;
    unsigned char *payload = malloc(payload_len + 1U);
    char *reply = malloc(LAN_REPLY_LIMIT);
    if (!payload || !reply) {
        free(cipher);
        free(payload);
        free(reply);
        return NULL;
    }

    char *sealed = NULL;
    xSemaphoreTake(s_lan_lock, portMAX_DELAY);
    replay_slot_t *slot = replay_slot(nonce);
    if (!slot->used) {
        char aad[sizeof(request_aad_prefix) + CONVOAI_LAN_CHALLENGE_STR_SIZE - 1U];
        snprintf(aad, sizeof(aad), "%s%s", request_aad_prefix, s_challenge);
        size_t opened_len = 0U;
        if (psa_aead_decrypt(s_key_id, PSA_ALG_GCM, nonce, sizeof(nonce),
                             (const unsigned char *)aad, strlen(aad), cipher, decoded_len,
                             payload, payload_len, &opened_len) == PSA_SUCCESS && opened_len == payload_len) {
            *authorized = true;
            slot->used = true;
            memcpy(slot->nonce, nonce, sizeof(nonce));
            s_replay_count++;
            payload[payload_len] = '\0';
            cJSON *json = cJSON_ParseWithLengthOpts((const char *)payload, payload_len + 1U, NULL, true);
            (void)convoai_local_talk_dispatch_json(json, LOCAL_TALK_LAN, reply, LAN_REPLY_LIMIT);
            cJSON_Delete(json);
            sealed = seal_reply(nonce_hex, reply);
            if (s_replay_count == NONCE_LIMIT) rotate_challenge();
        }
    }
    xSemaphoreGive(s_lan_lock);
    mbedtls_platform_zeroize(payload, payload_len + 1U);
    mbedtls_platform_zeroize(reply, LAN_REPLY_LIMIT);
    free(cipher);
    free(payload);
    free(reply);
    return sealed;
}

esp_err_t convoai_local_lan_post(httpd_req_t *request)
{
    if (!convoai_local_lan_key_ready() || !convoai_cloud_network_ready()) {
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "");
    }
    if (request->content_len == 0U || request->content_len > LAN_BODY_LIMIT) {
        httpd_resp_set_status(request, "413 Payload Too Large");
        return httpd_resp_sendstr(request, "");
    }

    char *body = malloc(request->content_len + 1U);
    if (!body) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    size_t read = 0U;
    while (read < request->content_len) {
        const int received = httpd_req_recv(request, body + read, request->content_len - read);
        if (received <= 0) {
            free(body);
            return httpd_resp_send_err(request, HTTPD_408_REQ_TIMEOUT, "Incomplete request");
        }
        read += (size_t)received;
    }
    body[read] = '\0';
    cJSON *json = cJSON_ParseWithLengthOpts(body, read + 1U, NULL, true);
    free(body);
    if (!json) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid envelope");

    bool authorized = false;
    char *sealed = process_envelope(json, &authorized);
    cJSON_Delete(json);
    if (!sealed) {
        httpd_resp_set_status(request, authorized ? "500 Internal Server Error" : "401 Unauthorized");
        return httpd_resp_sendstr(request, "");
    }
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    const esp_err_t result = httpd_resp_sendstr(request, sealed);
    free(sealed);
    return result;
}

#if CONFIG_HTTPD_WS_SUPPORT
esp_err_t convoai_local_lan_ws(httpd_req_t *request)
{
    if (!convoai_local_lan_key_ready() || !convoai_cloud_network_ready()) return ESP_FAIL;
    if (httpd_ws_get_fd_info(request->handle, httpd_req_to_sockfd(request)) != HTTPD_WS_CLIENT_WEBSOCKET) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "WebSocket upgrade required");
    }

    httpd_ws_frame_t inbound = {0};
    esp_err_t result = httpd_ws_recv_frame(request, &inbound, 0);
    if (result != ESP_OK) return result;
    if (inbound.type == HTTPD_WS_TYPE_PONG) {
        if (inbound.len == 0) return ESP_OK;
        uint8_t payload[125]; /* RFC 6455 maximum control frame payload */
        inbound.payload = payload;
        return httpd_ws_recv_frame(request, &inbound, sizeof(payload));
    }
    if (inbound.type != HTTPD_WS_TYPE_TEXT || !inbound.final ||
        inbound.len == 0 || inbound.len > LAN_BODY_LIMIT) return ESP_ERR_INVALID_ARG;
    inbound.payload = malloc(inbound.len + 1U);
    if (!inbound.payload) return ESP_ERR_NO_MEM;
    result = httpd_ws_recv_frame(request, &inbound, inbound.len);
    if (result != ESP_OK) {
        free(inbound.payload);
        return result;
    }
    inbound.payload[inbound.len] = 0;
    cJSON *json = cJSON_ParseWithLengthOpts((const char *)inbound.payload, inbound.len + 1U, NULL, true);
    free(inbound.payload);
    if (!json) return ESP_ERR_INVALID_ARG;
    bool authorized;
    char *sealed = process_envelope(json, &authorized);
    cJSON_Delete(json);
    if (!sealed) return ESP_FAIL;
    httpd_ws_frame_t response = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)sealed,
        .len = strlen(sealed),
    };
    result = httpd_ws_send_frame(request, &response);
    free(sealed);
    return result;
}
#endif
