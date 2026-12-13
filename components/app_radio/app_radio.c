// SPDX-License-Identifier: Apache-2.0

#include "app_radio.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bundle_gsp.h"
#include "stations_generated.h"

/* The render task owns events; the player task owns set_state. The only fields both
 * touch are atomics, and view updates go through thread-safe GSP setters. */
#define LOCK_TICK_MS 200
#define LOCK_DIM_AFTER_TICKS (5000 / LOCK_TICK_MS) /* Bright for 5 s, then dim until touched. */
#define SWITCH_SETTLE_MS 700        /* Wait this long after a swipe before connecting. */
#define SWITCH_SETTLE_TICKS ((SWITCH_SETTLE_MS + LOCK_TICK_MS - 1) / LOCK_TICK_MS)
#define LOCK_PAGE_OPEN 1            /* The empty page revealed by swiping the lock away. */
#define MIN_VALID_EPOCH 1700000000L /* Before SNTP sets the clock, time() is near zero. */

struct app_radio {
    esp_gsp_handle_t ui;
    app_radio_actions_t actions;
    _Atomic bool want_play;
    _Atomic int state;
    _Atomic int station;        /* The station on screen (the flow's page). */
    /* Station swiping: only the GSP timer (render task) touches these. */
    int selected;               /* Last page seen in the flow. */
    int playing_station;        /* Last station handed to the player, -1 before any. */
    bool settle_pending;
    unsigned settle_ticks;
    /* Lock screen: other tasks only flip want_lock; the GSP timer owns everything else. */
    _Atomic bool want_lock;
    void *lock_timer;
    bool lock_shown;
    bool lock_dimmed;
    unsigned lock_idle_ticks;
    char clock_text[8];
    char date_text[40];
};

int app_radio_station_count(void)
{
    return APP_RADIO_STATION_COUNT;
}

const char *app_radio_station_id(int index)
{
    return (index >= 0 && index < APP_RADIO_STATION_COUNT) ? k_station_ids[index] : NULL;
}

const char *app_radio_station_name(int index)
{
    return (index >= 0 && index < APP_RADIO_STATION_COUNT) ? k_station_names[index] : NULL;
}

static const char *status_text(app_radio_state_t state)
{
    switch (state) {
    case APP_RADIO_STATE_CONNECTING: return "Connecting";
    case APP_RADIO_STATE_BUFFERING:  return "Buffering";
    case APP_RADIO_STATE_RETRYING:   return "Reconnecting";
    case APP_RADIO_STATE_ERROR:      return "Error";
    case APP_RADIO_STATE_IDLE:       return "Stopped";
    case APP_RADIO_STATE_PLAYING:
    default:                         return "LIVE";
    }
}

static bool is_active(app_radio_state_t state)
{
    return state != APP_RADIO_STATE_IDLE && state != APP_RADIO_STATE_ERROR;
}

/* ------------------------------------------------------------------ views */

/* Move a station flow to page, unless it is already there. */
static esp_gsp_err_t sync_flow(struct app_radio *radio, gsp_component_key_t key, int page)
{
    uint16_t current = 0;
    if (esp_gsp_page_flow_get_page(radio->ui, key, &current) == ESP_GSP_OK && current == page) {
        return ESP_GSP_OK;
    }
    return esp_gsp_page_flow_set_page(radio->ui, key, (uint16_t)page, false);
}

/* The station flow and the lock screen's logo flow always show the same station. */
static esp_gsp_err_t show_station(struct app_radio *radio, int station)
{
    const esp_gsp_err_t main_err = sync_flow(radio, GSP_RADIO_OBJ_KEY_STATIONS, station);
    const esp_gsp_err_t lock_err = sync_flow(radio, GSP_RADIO_OBJ_KEY_LOCK_STATIONS, station);
    return main_err != ESP_GSP_OK ? main_err : lock_err;
}

static esp_gsp_err_t show_state(struct app_radio *radio, app_radio_state_t state)
{
    (void)gsp_radio_lock_status_set_text(radio->ui, status_text(state));
    esp_gsp_err_t err = gsp_radio_station_status_set_text(radio->ui, status_text(state));
    const esp_gsp_err_t pause_err = gsp_radio_icon_pause_set_visible(radio->ui, is_active(state));
    const esp_gsp_err_t play_err = gsp_radio_icon_play_set_visible(radio->ui, !is_active(state));
    (void)gsp_radio_lock_icon_pause_set_visible(radio->ui, is_active(state));
    (void)gsp_radio_lock_icon_play_set_visible(radio->ui, !is_active(state));
    if (err == ESP_GSP_OK) {
        err = pause_err != ESP_GSP_OK ? pause_err : play_err;
    }
    return err;
}

static void set_wanted(struct app_radio *radio, bool want, app_radio_state_t state)
{
    atomic_store(&radio->want_play, want);
    atomic_store(&radio->state, state);
    (void)show_state(radio, state);
}

static void start_station(struct app_radio *radio, int station)
{
    if (!app_radio_station_id(station)) {
        return;
    }
    atomic_store(&radio->station, station);
    radio->playing_station = station;
    (void)show_station(radio, station);
    set_wanted(radio, true, APP_RADIO_STATE_CONNECTING);
    if (radio->actions.on_play) {
        radio->actions.on_play(station, radio->actions.ctx);
    }
}

static void stop_playback(struct app_radio *radio)
{
    set_wanted(radio, false, APP_RADIO_STATE_IDLE);
    if (radio->actions.on_stop) {
        radio->actions.on_stop(radio->actions.ctx);
    }
}

/* ------------------------------------------------------------------ station swiping */

/* Follow the flow the user can swipe: the station flow, or the lock screen's logo flow while
 * locked. A swipe changes the station on screen at once; the player only switches after the
 * page has stayed put for SWITCH_SETTLE_MS, and only if playing. */
static void poll_station(struct app_radio *radio)
{
    const gsp_component_key_t key = radio->lock_shown ? GSP_RADIO_OBJ_KEY_LOCK_STATIONS
                                                      : GSP_RADIO_OBJ_KEY_STATIONS;
    uint16_t page = 0;
    bool dragging = false;
    if (esp_gsp_page_flow_get_page(radio->ui, key, &page) != ESP_GSP_OK ||
        page >= APP_RADIO_STATION_COUNT) {
        return;
    }
    (void)esp_gsp_page_flow_is_dragging(radio->ui, key, &dragging);
    if ((int)page != radio->selected) {
        radio->selected = page;
        atomic_store(&radio->station, (int)page);
        (void)show_station(radio, page);
        radio->settle_ticks = 0;
        radio->settle_pending = true;
        const bool switching = atomic_load(&radio->want_play) && (int)page != radio->playing_station;
        (void)show_state(radio, switching ? APP_RADIO_STATE_CONNECTING
                                           : (app_radio_state_t)atomic_load(&radio->state));
    } else if (radio->settle_pending && !dragging && ++radio->settle_ticks >= SWITCH_SETTLE_TICKS) {
        radio->settle_pending = false;
        if (atomic_load(&radio->want_play) && radio->selected != radio->playing_station) {
            start_station(radio, radio->selected);
        }
        if (radio->actions.on_station) {
            radio->actions.on_station(radio->selected, radio->actions.ctx);
        }
    }
}

/* ------------------------------------------------------------------ lock screen */

/* Weekday names for the lock screen date; tm_wday 0 is Sunday. */
static const char *const k_weekday_ko[7] = {"일", "월", "화", "수", "목", "금", "토"};

/* Refresh the date and time labels; only touch a label whose text changed. */
static void update_clock(struct app_radio *radio)
{
    char clock[sizeof(radio->clock_text)] = "--:--";
    char date[sizeof(radio->date_text)] = "시간 동기화 중";
    const time_t now = time(NULL);
    struct tm local;
    if (now > MIN_VALID_EPOCH && localtime_r(&now, &local)) {
        (void)strftime(clock, sizeof(clock), "%H:%M", &local);
        (void)snprintf(date, sizeof(date), "%d년 %d월 %d일 (%s)", local.tm_year + 1900, local.tm_mon + 1,
                       local.tm_mday, k_weekday_ko[local.tm_wday]);
    }
    if (strcmp(clock, radio->clock_text) != 0) {
        memcpy(radio->clock_text, clock, sizeof(clock));
        (void)gsp_radio_lock_time_set_text(radio->ui, clock);
    }
    if (strcmp(date, radio->date_text) != 0) {
        memcpy(radio->date_text, date, sizeof(date));
        (void)gsp_radio_lock_date_set_text(radio->ui, date);
    }
}

/* A touch while locked: restore the brightness and restart the 5 s countdown. */
static void wake_lock(struct app_radio *radio)
{
    radio->lock_idle_ticks = 0;
    if (radio->lock_dimmed) {
        radio->lock_dimmed = false;
        if (radio->actions.on_dim) {
            radio->actions.on_dim(false, radio->actions.ctx);
        }
    }
}

static void hide_lock(struct app_radio *radio)
{
    radio->lock_dimmed = false;
    (void)gsp_radio_view_lock_set_visible(radio->ui, false);
    (void)esp_gsp_component_set_enabled(radio->ui, GSP_RADIO_OBJ_KEY_STATIONS, true);
    (void)esp_gsp_page_flow_set_page(radio->ui, GSP_RADIO_OBJ_KEY_LOCK_FLOW, 0, false);
    radio->lock_shown = false;
    if (radio->actions.on_lock) {
        radio->actions.on_lock(false, radio->actions.ctx);
    }
}

/* Runs on the render task: shows or hides the lock, keeps the clock, detects the swipe. */
static void lock_tick(esp_gsp_handle_t ui, void *ctx)
{
    (void)ui;
    struct app_radio *radio = ctx;
    poll_station(radio);
    const bool want = atomic_load(&radio->want_lock);
    if (want && !radio->lock_shown) {
        radio->clock_text[0] = '\0';
        radio->date_text[0] = '\0';
        update_clock(radio);
        (void)esp_gsp_page_flow_set_page(radio->ui, GSP_RADIO_OBJ_KEY_LOCK_FLOW, 0, false);
        (void)gsp_radio_view_lock_set_visible(radio->ui, true);
        /* Behind the lock only the card flow may react to swipes. */
        (void)esp_gsp_component_set_enabled(radio->ui, GSP_RADIO_OBJ_KEY_STATIONS, false);
        radio->lock_shown = true;
        radio->lock_dimmed = false;
        radio->lock_idle_ticks = 0;
        if (radio->actions.on_lock) {
            radio->actions.on_lock(true, radio->actions.ctx);
        }
    } else if (!want && radio->lock_shown) {
        hide_lock(radio);
    } else if (radio->lock_shown) {
        uint16_t page = 0;
        if (esp_gsp_page_flow_get_page(radio->ui, GSP_RADIO_OBJ_KEY_LOCK_FLOW, &page) == ESP_GSP_OK &&
            page == LOCK_PAGE_OPEN) {
            atomic_store(&radio->want_lock, false);
            hide_lock(radio);
        } else {
            update_clock(radio);
            if (!radio->lock_dimmed && ++radio->lock_idle_ticks >= LOCK_DIM_AFTER_TICKS) {
                radio->lock_dimmed = true;
                if (radio->actions.on_dim) {
                    radio->actions.on_dim(true, radio->actions.ctx);
                }
            }
        }
    }
}

bool app_radio_toggle_lock(app_radio_handle_t handle)
{
    if (!handle) {
        return false;
    }
    const bool next = !atomic_load(&handle->want_lock);
    atomic_store(&handle->want_lock, next);
    return next;
}

static void toggle_playback(struct app_radio *radio)
{
    if (atomic_load(&radio->want_play)) {
        stop_playback(radio);
    } else {
        start_station(radio, atomic_load(&radio->station));
    }
}

/* ------------------------------------------------------------------ events */

static void on_event(esp_gsp_handle_t ui, const esp_gsp_event_t *event, void *ctx)
{
    (void)ui;
    struct app_radio *radio = ctx;
    if (gsp_radio_event_is_toggle(event)) {
        toggle_playback(radio);
    } else if (gsp_radio_event_is_lock_wake(event)) {
        wake_lock(radio);
    } else if (gsp_radio_event_is_lock_toggle(event)) {
        /* The first touch on a dimmed screen only wakes it. */
        const bool was_dimmed = radio->lock_dimmed;
        wake_lock(radio);
        if (!was_dimmed) {
            toggle_playback(radio);
        }
    } else if (gsp_radio_event_is_volume(event)) {
        int percent = (int)(int32_t)event->arg;
        percent = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
        if (radio->actions.on_volume) {
            radio->actions.on_volume(percent, radio->actions.ctx);
        }
    }
}

esp_gsp_err_t app_radio_create(esp_gsp_handle_t ui, const app_radio_actions_t *actions,
                               app_radio_handle_t *out_handle)
{
    if (!out_handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;
    if (!ui) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_radio *radio = calloc(1, sizeof(*radio));
    if (!radio) {
        return ESP_GSP_ERR_NO_MEM;
    }
    radio->ui = ui;
    if (actions) {
        radio->actions = *actions;
    }
    atomic_init(&radio->want_play, false);
    atomic_init(&radio->state, APP_RADIO_STATE_IDLE);
    atomic_init(&radio->station, 0);
    atomic_init(&radio->want_lock, false);
    const int initial = app_radio_station_id(radio->actions.initial_station) ? radio->actions.initial_station : 0;
    atomic_init(&radio->station, initial);
    radio->selected = initial;
    radio->playing_station = -1;

    esp_gsp_err_t err = show_station(radio, initial);
    if (err == ESP_GSP_OK) {
        err = esp_gsp_page_flow_set_page(ui, GSP_RADIO_OBJ_KEY_STATIONS, (uint16_t)initial, false);
    }
    if (err == ESP_GSP_OK) {
        err = show_state(radio, APP_RADIO_STATE_IDLE);
    }
    if (err == ESP_GSP_OK) {
        radio->lock_timer = esp_gsp_timer_create(ui, LOCK_TICK_MS, lock_tick, radio);
        if (!radio->lock_timer) {
            err = ESP_GSP_ERR_NO_MEM;
        }
    }
    if (err == ESP_GSP_OK) {
        /* Publish only a fully initialized context; dispatch may start now. */
        err = esp_gsp_on_event(ui, on_event, radio);
    }
    if (err != ESP_GSP_OK) {
        if (radio->lock_timer) {
            (void)esp_gsp_timer_delete(ui, radio->lock_timer);
        }
        free(radio);
        return err;
    }
    *out_handle = radio;
    return ESP_GSP_OK;
}

/* ------------------------------------------------------------------ updates */

esp_gsp_err_t app_radio_set_state(app_radio_handle_t handle, app_radio_state_t state)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    if (!is_active(state)) {
        /* The player has stopped or given up: the button returns to PLAY. */
        atomic_store(&handle->want_play, false);
    } else if (!atomic_load(&handle->want_play)) {
        return ESP_GSP_OK; /* Late report after the user pressed STOP. */
    }
    atomic_store(&handle->state, state);
    return show_state(handle, state);
}

bool app_radio_wants_play(app_radio_handle_t handle)
{
    return handle && atomic_load(&handle->want_play);
}

esp_gsp_err_t app_radio_destroy(app_radio_handle_t *handle)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_radio *radio = *handle;
    if (!radio) {
        return ESP_GSP_OK;
    }
    const esp_gsp_err_t err = esp_gsp_on_event(radio->ui, NULL, NULL);
    if (err != ESP_GSP_OK) {
        return err;
    }
    if (radio->lock_timer) {
        (void)esp_gsp_timer_delete(radio->ui, radio->lock_timer);
    }
    free(radio);
    *handle = NULL;
    return ESP_GSP_OK;
}
