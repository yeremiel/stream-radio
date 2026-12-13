// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque UI controller; ownership and threading contracts: ../README.md. */
typedef struct app_radio *app_radio_handle_t;

/** What the player is doing, as shown to the user. */
typedef enum {
    APP_RADIO_STATE_IDLE,        /**< Stopped; the button offers PLAY. */
    APP_RADIO_STATE_CONNECTING,  /**< Wi-Fi or HTTP connection in progress. */
    APP_RADIO_STATE_BUFFERING,   /**< Connected; filling the playback buffer. */
    APP_RADIO_STATE_PLAYING,     /**< Audio is playing. */
    APP_RADIO_STATE_RETRYING,    /**< Stream dropped; reconnecting to the live edge. */
    APP_RADIO_STATE_ERROR,       /**< Gave up; the button offers PLAY again. */
} app_radio_state_t;

/** Player requests raised by the UI. Callbacks run on the GSP render task and
 * must not block: post a message to the player's own task and return. */
typedef struct {
    /** Start playing a station: PLAY pressed, or the user swiped to another station while
     * playing (reported once the swipe has settled). */
    void (*on_play)(int station, void *ctx);
    /** STOP pressed. */
    void (*on_stop)(void *ctx);
    /** The station on screen changed and has settled (playing or not); remember it. */
    void (*on_station)(int station, void *ctx);
    /** Station to show at startup; out of range means the first one. */
    int initial_station;
    /** Volume slider released at percent (0..100). */
    void (*on_volume)(int percent, void *ctx);
    /** The lock screen appeared (true) or went away (false); dim or restore the panel.
     * Runs on the GSP render task and must not block. */
    void (*on_lock)(bool locked, void *ctx);
    /** While locked, the screen dims after 5 s without a touch (true) and brightens on the
     * next touch (false). Runs on the GSP render task and must not block. */
    void (*on_dim)(bool dimmed, void *ctx);
    void *ctx;
} app_radio_actions_t;

/** Number of stations in the carousel, the stream server's ID for one of them (used in stream
 * URLs) and its display name (Japanese, UTF-8). */
int app_radio_station_count(void);
const char *app_radio_station_id(int index);   /**< NULL when index is out of range. */
const char *app_radio_station_name(int index); /**< NULL when index is out of range. */

/** Create the controller for ui; the caller owns *out_handle. actions is copied.
 * Returns ESP_GSP_OK or a GSP error; clears *out_handle on failure. */
esp_gsp_err_t app_radio_create(esp_gsp_handle_t ui, const app_radio_actions_t *actions,
                               app_radio_handle_t *out_handle);

/** Report player state; callable from any task. A state that arrives after the
 * user pressed STOP is ignored, except IDLE and ERROR. IDLE and ERROR also
 * return the button to PLAY. Returns ESP_GSP_OK or a GSP error. */
esp_gsp_err_t app_radio_set_state(app_radio_handle_t handle, app_radio_state_t state);

/** Lock or unlock the screen (AI button); callable from any task. Returns true when the
 * request is to lock. The lock screen shows the date, time, current station logo and
 * state; swiping it up also unlocks. Playback is not affected. */
bool app_radio_toggle_lock(app_radio_handle_t handle);

/** True while the user wants playback (between PLAY and STOP/IDLE/ERROR). */
bool app_radio_wants_play(app_radio_handle_t handle);

/** Detach callbacks, release the controller and clear *handle.
 * Quiesce event/timer dispatch and all set_state callers first. */
esp_gsp_err_t app_radio_destroy(app_radio_handle_t *handle);

#ifdef __cplusplus
}
#endif
