// SPDX-License-Identifier: Apache-2.0
// Host adapter: a scripted player stands in for the device's network and audio
// stack so the shared controller and scene can be exercised in the simulator.
#include <stdio.h>
#include <stdlib.h>
#include "app_radio.h"
#include "gsp_sim_bridge.h"

#define SIM_STEP_MS 1000

/* One scripted step per tick after PLAY: what the real player would report. */
static const app_radio_state_t sim_script[] = {
    APP_RADIO_STATE_BUFFERING,
    APP_RADIO_STATE_PLAYING,
    APP_RADIO_STATE_PLAYING,
    APP_RADIO_STATE_PLAYING,
    APP_RADIO_STATE_RETRYING,   /* simulated Wi-Fi drop */
    APP_RADIO_STATE_RETRYING,
    APP_RADIO_STATE_PLAYING,
};
#define SIM_SCRIPT_LEN (sizeof(sim_script) / sizeof(sim_script[0]))

/* The bridge ABI has no caller context. Keep only owned handles here. */
static struct {
    esp_gsp_handle_t ui;
    app_radio_handle_t radio;
    void *timer;
    unsigned step;
    unsigned plays;
    bool lock_pressed;
} backend;

static void sim_stop_timer(void)
{
    if (backend.timer) {
        (void)esp_gsp_timer_delete(backend.ui, backend.timer);
        backend.timer = NULL;
    }
}

static void sim_tick(esp_gsp_handle_t ui, void *ctx)
{
    (void)ui;
    (void)ctx;
    if (backend.step >= SIM_SCRIPT_LEN) {
        sim_stop_timer();
        return;
    }
    /* The simulator has no AI button: RADIO_SIM_LOCK=1 presses it once, mid-playback. */
    if (backend.step == 2 && getenv("RADIO_SIM_LOCK") && !backend.lock_pressed) {
        backend.lock_pressed = true;
        fprintf(stderr, "radio_backend: AI button -> lock=%d\n", (int)app_radio_toggle_lock(backend.radio));
    }
    const app_radio_state_t next = sim_script[backend.step++];
    fprintf(stderr, "radio_backend: state=%d\n", (int)next);
    (void)app_radio_set_state(backend.radio, next);
}

static void sim_on_play(int station, void *ctx)
{
    (void)ctx;
    fprintf(stderr, "radio_backend: play station=%d id=%s\n", station, app_radio_station_id(station));
    sim_stop_timer();
    backend.plays++;
    backend.step = 0;
    backend.timer = esp_gsp_timer_create(backend.ui, SIM_STEP_MS, sim_tick, NULL);
}

static void sim_on_stop(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "radio_backend: stop\n");
    sim_stop_timer();
}

static void sim_on_station(int station, void *ctx)
{
    (void)ctx;
    fprintf(stderr, "radio_backend: station settled=%d\n", station);
}

static void sim_on_volume(int percent, void *ctx)
{
    (void)ctx;
    fprintf(stderr, "radio_backend: volume=%d\n", percent);
}

static void sim_on_lock(bool locked, void *ctx)
{
    (void)ctx;
    fprintf(stderr, "radio_backend: lock=%d\n", (int)locked);
}

static void sim_on_dim(bool dimmed, void *ctx)
{
    (void)ctx;
    fprintf(stderr, "radio_backend: dim=%d\n", (int)dimmed);
}

esp_gsp_err_t gsp_bridge_app_init(esp_gsp_handle_t ui)
{
    backend.ui = ui;
    const app_radio_actions_t actions = {
        .on_play = sim_on_play, .on_stop = sim_on_stop, .on_station = sim_on_station,
        .initial_station = getenv("RADIO_SIM_START") ? atoi(getenv("RADIO_SIM_START")) : 0,
        .on_volume = sim_on_volume, .on_lock = sim_on_lock, .on_dim = sim_on_dim};
    return app_radio_create(ui, &actions, &backend.radio);
}

void gsp_bridge_app_deinit(esp_gsp_handle_t ui)
{
    (void)ui;
    fprintf(stderr, "radio_backend: plays=%u wants_play=%d\n", backend.plays,
            (int)app_radio_wants_play(backend.radio));
    /* The bridge calls deinit after poll exits; no callbacks can use the state. */
    sim_stop_timer();
    const esp_gsp_err_t err = app_radio_destroy(&backend.radio);
    if (err != ESP_GSP_OK) {
        fprintf(stderr, "radio_backend: cleanup failed (%d)\n", err);
    }
}
