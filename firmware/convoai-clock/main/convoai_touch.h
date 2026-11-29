/**
 * @file convoai_touch.h
 * @brief OpenGND SKU-01 Capacitive Touch Driver (CST226SE @ 0x5A on Shared I2C1)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CONVOAI_TOUCH_H
#define CONVOAI_TOUCH_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t convoai_touch_init(void);
bool convoai_touch_is_ready(void);
bool convoai_touch_poll(int *out_x, int *out_y, bool *out_down);

#ifdef __cplusplus
}
#endif

#endif /* CONVOAI_TOUCH_H */
