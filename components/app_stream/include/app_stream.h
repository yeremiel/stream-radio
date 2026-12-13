// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include "app_radio.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque live-radio player: Wi-Fi, HTTPS stream, AAC decode and speaker output. */
typedef struct app_stream *app_stream_handle_t;

/** Create the player; it reports progress through radio (borrowed, must outlive it).
 * Starts two worker tasks that stay alive until reboot.
 * Returns ESP_OK or an allocation/task error; clears *out_handle on failure. */
esp_err_t app_stream_create(app_radio_handle_t radio, app_stream_handle_t *out_handle);

/** Start playing a station (index into the app_radio station list), or switch to it.
 * Never blocks: safe to call from the GSP render task. */
void app_stream_play(app_stream_handle_t handle, int station);

/** Stop playback. Never blocks. The speaker is silenced at once; the connection is
 * released within the read timeout. */
void app_stream_stop(app_stream_handle_t handle);

/** Set the speaker volume (0..100). Never blocks; applied by the audio task. */
void app_stream_set_volume(app_stream_handle_t handle, int percent);

#ifdef __cplusplus
}
#endif
