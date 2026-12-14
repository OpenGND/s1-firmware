/**
 * @file convoai_http.h
 * @brief Port-80 REST API for ConvoAI Device Config, Audio Test & Live State
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CONVOAI_HTTP_H
#define CONVOAI_HTTP_H

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*convoai_http_dirty_cb_t)(void);

esp_err_t convoai_http_register(httpd_handle_t server, convoai_http_dirty_cb_t on_dirty);

#ifdef __cplusplus
}
#endif

#endif /* CONVOAI_HTTP_H */
