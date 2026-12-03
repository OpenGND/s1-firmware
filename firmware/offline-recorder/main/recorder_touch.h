/**
 * @file recorder_touch.h
 * @brief OpenGND SKU-01 Capacitive Touch Driver (CST226SE @ 0x5A on Shared I2C1)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RECORDER_TOUCH_H
#define RECORDER_TOUCH_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Attach CST226SE (0x5A) using `opengnd_lcd_hil_get_i2c_bus()`.
 *        Must be called after `opengnd_lcd_hil_init()` completes shared IO9 reset.
 */
esp_err_t recorder_touch_init(void);

/** @brief Return true if CST226SE touch controller responded at 0x5A. */
bool recorder_touch_is_ready(void);

/**
 * @brief Poll CST226SE touch coordinates mapped to 320x240 landscape.
 * @return true if finger is currently down (`*out_down == true`).
 */
bool recorder_touch_poll(int *out_x, int *out_y, bool *out_down);

#ifdef __cplusplus
}
#endif

#endif /* RECORDER_TOUCH_H */
