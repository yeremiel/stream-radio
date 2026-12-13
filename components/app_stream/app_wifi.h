// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start Wi-Fi STA with the credentials saved in Vibe Mode. Idempotent.
 * Returns ESP_ERR_NOT_FOUND when Vibe Mode has no credentials saved,
 * another error when the saved pair is unusable or the driver fails. */
esp_err_t app_wifi_start(void);

/** Wait until the station has an IP address; false on timeout. */
bool app_wifi_wait_connected(TickType_t timeout);

/** True while the station holds an IP address. */
bool app_wifi_is_connected(void);

#ifdef __cplusplus
}
#endif
