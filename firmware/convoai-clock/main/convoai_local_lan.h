/** Authenticated, encrypted LAN transport for Desktop intercom. SPDX-License-Identifier: Apache-2.0 */
#ifndef CONVOAI_LOCAL_LAN_H
#define CONVOAI_LOCAL_LAN_H

#include <stdbool.h>

#include "esp_http_server.h"

#define CONVOAI_LAN_CHALLENGE_STR_SIZE 33U

void convoai_local_lan_init(void);
bool convoai_local_lan_key_ready(void);
void convoai_local_lan_challenge(char out[CONVOAI_LAN_CHALLENGE_STR_SIZE]);
/** The caller must only accept provisioning over the physical USB listener. */
bool convoai_local_lan_provision_usb(const char *encoded);
#if CONFIG_HTTPD_WS_SUPPORT
esp_err_t convoai_local_lan_ws(httpd_req_t *request);
#endif
esp_err_t convoai_local_lan_post(httpd_req_t *request);

#endif
