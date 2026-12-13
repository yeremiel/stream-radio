// SPDX-License-Identifier: Apache-2.0
//
// Live radio player. Two tasks share a PSRAM ring buffer:
//   net_task   HTTPS GET of the server's continuous ADTS stream -> ring buffer,
//              reconnecting to the live edge with exponential backoff.
//   audio_task ring buffer -> HE-AAC decode -> mono downmix -> ES8311 speaker.
// A generation counter ends the current session: STOP bumps it, both tasks
// notice, and the speaker is closed immediately.

#include "app_stream.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_wifi.h"
#include "bsp/esp_mosaico.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_aac_dec.h"
#include "esp_codec_dev.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"

#if __has_include("stream_config.local.h")
#include "stream_config.local.h"
#else
#error "Copy components/app_stream/stream_config.example.h to stream_config.local.h and set the stream server URL."
#endif

/* Optional. When set, requests carry "Authorization: Bearer <token>". Never log it. */
#ifndef STREAM_TOKEN
#define STREAM_TOKEN ""
#endif

static const char *TAG = "app_stream";

#define DEFAULT_STATION 0

#define RING_BYTES (128 * 1024)       /* Holds the server's ~92 KB connect burst. */
#define PREBUFFER_BYTES (40 * 1024)   /* ~6.5 s at 49 kbps before playback starts. */
#define REBUFFER_BYTES (20 * 1024)    /* ~3 s after an underrun. */
#define UNDERRUN_MS 1000              /* No data for this long -> back to buffering. */
#define HTTP_TIMEOUT_MS 3000          /* Also bounds how fast STOP releases the socket. */
#define STALL_MS 9000                 /* No bytes for this long -> treat as dropped. */
#define GIVE_UP_MS 60000              /* Continuous failure before reporting an error. */
#define BACKOFF_MIN_MS 1000
#define BACKOFF_MAX_MS 8000
#define WIFI_WAIT_MS 20000
#define READ_CHUNK 2048
#define PCM_BYTES 8192                /* One HE-AAC frame: 2048 samples x 2 ch x 16 bit. */
#define DEFAULT_VOLUME_PERCENT 60   /* Matches the slider's initial value in the scene. */
#define STATS_PERIOD_MS 10000
#define DISCONTINUITY_WAIT_MS 500    /* Net task waits this long for the audio task to restart the decoder. */

struct app_stream {
    app_radio_handle_t radio;
    RingbufHandle_t ring;
    TaskHandle_t net_task;
    TaskHandle_t audio_task;
    esp_codec_dev_handle_t speaker;
    _Atomic bool want;
    _Atomic int station;           /* Index into the app_radio station list. */
    _Atomic int volume;            /* 0..100, applied by the audio task. */
    _Atomic uint32_t generation;
    _Atomic bool net_down;         /* The stream is reconnecting; audio must not claim PLAYING. */
    _Atomic bool resync_ui;        /* Net task changed the UI state; audio must re-announce its own. */
    _Atomic uint32_t discontinuity_req; /* Net task: a new connection is about to feed the ring. */
    _Atomic uint32_t discontinuity_ack; /* Audio task: old tail dropped and decoder restarted. */
    _Atomic uint32_t reconnects;
    _Atomic uint32_t underruns;
    _Atomic uint32_t rx_bytes;
};

static void report(struct app_stream *s, app_radio_state_t state)
{
    (void)app_radio_set_state(s->radio, state);
}

static size_t ring_fill(const struct app_stream *s)
{
    return RING_BYTES - xRingbufferGetCurFreeSize(s->ring);
}

static void ring_flush(struct app_stream *s)
{
    size_t size = 0;
    void *item;
    while ((item = xRingbufferReceiveUpTo(s->ring, &size, 0, RING_BYTES)) != NULL) {
        vRingbufferReturnItem(s->ring, item);
    }
}

static bool session_live(struct app_stream *s, uint32_t generation)
{
    return atomic_load(&s->want) && atomic_load(&s->generation) == generation;
}

/* Give up: stop the session and let the UI return to PLAY. */
static void fail_session(struct app_stream *s, uint32_t generation)
{
    if (atomic_load(&s->generation) == generation) {
        atomic_store(&s->want, false);
        atomic_fetch_add(&s->generation, 1);
    }
    report(s, APP_RADIO_STATE_ERROR);
}

static void wake_tasks(struct app_stream *s)
{
    if (s->net_task) {
        xTaskNotifyGive(s->net_task);
    }
    if (s->audio_task) {
        xTaskNotifyGive(s->audio_task);
    }
}

void app_stream_play(app_stream_handle_t s, int station)
{
    if (!s || !app_radio_station_id(station)) {
        return;
    }
    atomic_store(&s->station, station);
    atomic_store(&s->want, true);
    atomic_fetch_add(&s->generation, 1);   /* A running session for another station ends. */
    wake_tasks(s);
}

void app_stream_stop(app_stream_handle_t s)
{
    if (!s) {
        return;
    }
    atomic_store(&s->want, false);
    atomic_fetch_add(&s->generation, 1);
    wake_tasks(s);
}

void app_stream_set_volume(app_stream_handle_t s, int percent)
{
    if (s) {
        atomic_store(&s->volume, percent < 0 ? 0 : (percent > 100 ? 100 : percent));
    }
}

/* ---------------------------------------------------------------- network */

typedef enum { FETCH_STOPPED, FETCH_FATAL, FETCH_RETRY } fetch_result_t;

/* A new connection does not continue the previous byte stream: the ring's tail may end
 * inside an ADTS frame, and feeding fresh frames after it leaves the HE-AAC decoder
 * out of sync (hissing, robotic voices). Ask the audio task to drop the old tail and
 * restart its decoder, and wait for it before the first byte goes into the ring. */
static void mark_discontinuity(struct app_stream *s, uint32_t generation)
{
    const uint32_t request = atomic_fetch_add(&s->discontinuity_req, 1) + 1;
    const int64_t deadline_us = esp_timer_get_time() + (int64_t)DISCONTINUITY_WAIT_MS * 1000;
    while (atomic_load(&s->discontinuity_ack) != request && session_live(s, generation) &&
           esp_timer_get_time() < deadline_us) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static esp_err_t set_auth_header(esp_http_client_handle_t client)
{
    if (sizeof(STREAM_TOKEN) <= 1) {
        return ESP_OK; /* No token configured. */
    }
    return esp_http_client_set_header(client, "Authorization", "Bearer " STREAM_TOKEN);
}

/* One HTTP connection: pump bytes into the ring until stopped, dropped or stalled. */
static fetch_result_t fetch_stream(struct app_stream *s, uint32_t generation, bool *got_data)
{
    char url[160];
    const char *station_id = app_radio_station_id(atomic_load(&s->station));
    if (!station_id) {
        return FETCH_FATAL;
    }
    const int url_len = snprintf(url, sizeof(url), "%s/stream/%s.aac", STREAM_BASE_URL, station_id);
    if (url_len <= 0 || url_len >= (int)sizeof(url)) {
        return FETCH_FATAL;
    }
    const esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        return FETCH_RETRY;
    }
    if (set_auth_header(client) != ESP_OK) {
        esp_http_client_cleanup(client);
        return FETCH_RETRY;
    }
    fetch_result_t result = FETCH_RETRY;
    uint8_t *chunk = heap_caps_malloc(READ_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!chunk) {
        esp_http_client_cleanup(client);
        return FETCH_RETRY;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect failed (%s)", esp_err_to_name(err));
        goto done;
    }
    (void)esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        /* The server may explain an error in a short plain-text body. */
        char reason[48] = {0};
        const int got = esp_http_client_read(client, reason, sizeof(reason) - 1);
        for (int i = 0; i < (got > 0 ? got : 0); i++) {
            if (reason[i] < 0x20 || reason[i] > 0x7e) {
                reason[i] = ' ';
            }
        }
        ESP_LOGW(TAG, "server answered HTTP %d: %s", status, got > 0 ? reason : "(no body)");
        /* 403 (area check) and 429 (stream limit) were seen to clear up on their own:
         * retry with backoff and let GIVE_UP_MS bound the total wait. A 401 (bad or
         * missing token) takes the same path and ends in the error state. */
        result = FETCH_RETRY;
        goto done;
    }
    ESP_LOGI(TAG, "stream open");

    int64_t last_rx_us = esp_timer_get_time();
    bool announced = false;
    while (session_live(s, generation)) {
        const int n = esp_http_client_read(client, (char *)chunk, READ_CHUNK);
        if (n > 0) {
            if (!announced) {
                mark_discontinuity(s, generation);
                announced = true;
            }
            last_rx_us = esp_timer_get_time();
            *got_data = true;
            atomic_store(&s->net_down, false);
            atomic_fetch_add(&s->rx_bytes, (uint32_t)n);
            size_t sent = 0;
            while (sent < (size_t)n && session_live(s, generation)) {
                /* A full ring applies TCP backpressure instead of dropping audio. */
                if (xRingbufferSend(s->ring, chunk + sent, n - sent, pdMS_TO_TICKS(200)) == pdTRUE) {
                    sent = n;
                }
            }
        } else if (n == 0 || (n < 0 && n != -ESP_ERR_HTTP_EAGAIN)) {
            ESP_LOGW(TAG, "stream ended (read=%d)", n);
            break;
        } else if ((esp_timer_get_time() - last_rx_us) / 1000 > STALL_MS) {
            ESP_LOGW(TAG, "stream stalled");
            break;
        }
    }
    result = session_live(s, generation) ? FETCH_RETRY : FETCH_STOPPED;

done:
    free(chunk);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return result;
}

/* Sleep up to ms, waking early when the session ends. Returns whether it is still live. */
static bool backoff_wait(struct app_stream *s, uint32_t generation, uint32_t ms)
{
    const int64_t end_us = esp_timer_get_time() + (int64_t)ms * 1000;
    while (session_live(s, generation) && esp_timer_get_time() < end_us) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return session_live(s, generation);
}

static void run_session(struct app_stream *s, uint32_t generation)
{
    report(s, APP_RADIO_STATE_CONNECTING);
    atomic_store(&s->net_down, true);

    const esp_err_t wifi_err = app_wifi_start();
    if (wifi_err != ESP_OK) {
        fail_session(s, generation);
        return;
    }
    if (!app_wifi_wait_connected(pdMS_TO_TICKS(WIFI_WAIT_MS))) {
        ESP_LOGW(TAG, "Wi-Fi did not connect in time");
        fail_session(s, generation);
        return;
    }

    uint32_t backoff_ms = BACKOFF_MIN_MS;
    int64_t failing_since_us = 0;
    bool was_streaming = false;
    bool down_reported = false;
    while (session_live(s, generation)) {
        if (!app_wifi_is_connected()) {
            /* The link is down: wait for it instead of spending attempts, and try at
             * once (minimum backoff) when it returns. */
            if (failing_since_us == 0) {
                failing_since_us = esp_timer_get_time();
            }
            if ((esp_timer_get_time() - failing_since_us) / 1000 > GIVE_UP_MS) {
                ESP_LOGE(TAG, "Wi-Fi did not come back; giving up");
                fail_session(s, generation);
                return;
            }
            atomic_store(&s->net_down, true);
            if (!down_reported) {
                down_reported = true;
                atomic_store(&s->resync_ui, true);
                report(s, was_streaming ? APP_RADIO_STATE_RETRYING : APP_RADIO_STATE_CONNECTING);
            }
            backoff_ms = BACKOFF_MIN_MS;
            (void)app_wifi_wait_connected(pdMS_TO_TICKS(250));
            continue;
        }
        down_reported = false;
        bool got_data = false;
        const fetch_result_t result = fetch_stream(s, generation, &got_data);
        if (result == FETCH_STOPPED) {
            return;
        }
        if (result == FETCH_FATAL) {
            fail_session(s, generation);
            return;
        }
        if (got_data) {
            failing_since_us = 0;          /* It worked for a while: restart the failure clock. */
            backoff_ms = BACKOFF_MIN_MS;
            was_streaming = true;
        } else if (failing_since_us == 0) {
            failing_since_us = esp_timer_get_time();
        }
        if (failing_since_us != 0 &&
            (esp_timer_get_time() - failing_since_us) / 1000 > GIVE_UP_MS) {
            ESP_LOGE(TAG, "giving up after repeated failures");
            fail_session(s, generation);
            return;
        }
        atomic_store(&s->net_down, true);
        atomic_store(&s->resync_ui, true);
        atomic_fetch_add(&s->reconnects, 1);
        report(s, was_streaming ? APP_RADIO_STATE_RETRYING : APP_RADIO_STATE_CONNECTING);
        /* The ring keeps its audio; the server resumes with a fresh connect burst. */
        if (!backoff_wait(s, generation, backoff_ms)) {
            return;
        }
        backoff_ms = backoff_ms * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : backoff_ms * 2;
    }
}

static void net_task(void *arg)
{
    struct app_stream *s = arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (atomic_load(&s->want)) {
            const uint32_t generation = atomic_load(&s->generation);
            run_session(s, generation);
            /* Stopped or restarted: drain a pending notification and re-evaluate. */
            (void)ulTaskNotifyTake(pdTRUE, 0);
        }
    }
}

/* ------------------------------------------------------------------ audio */

typedef struct {
    esp_audio_simple_dec_handle_t dec;
    uint8_t *pcm;
    uint32_t pcm_size;
    bool speaker_open;
    uint32_t rate;
    int applied_volume;
} player_t;

static void speaker_close(struct app_stream *s, player_t *p)
{
    if (p->speaker_open) {
        (void)esp_codec_dev_close(s->speaker); /* Silences the output immediately. */
        p->speaker_open = false;
    }
}

static void player_reset(struct app_stream *s, player_t *p)
{
    speaker_close(s, p);
    if (p->dec) {
        esp_audio_simple_dec_close(p->dec);
        p->dec = NULL;
    }
    p->rate = 0;
}

static bool decoder_open(player_t *p)
{
    esp_audio_err_t err;
    esp_aac_dec_cfg_t aac = ESP_AAC_DEC_CONFIG_DEFAULT();
    aac.aac_plus_enable = true; /* The stream is HE-AAC: SBR must be on to get 48 kHz. */
    esp_audio_simple_dec_cfg_t cfg = {
        .dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC,
        .dec_cfg = &aac,
        .cfg_size = sizeof(aac),
    };
    err = esp_audio_simple_dec_open(&cfg, &p->dec);
    if (err != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "AAC decoder open failed (err=%d)", (int)err);
        p->dec = NULL;
    }
    return err == ESP_AUDIO_ERR_OK;
}

static void log_heap(const char *what)
{
    ESP_LOGI(TAG, "heap %s: internal free=%u largest=%u dma_largest=%u min=%u", what,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

/* Open the speaker at the rate the decoder reports; never assume 48 kHz. */
static bool speaker_open_for(struct app_stream *s, player_t *p, const esp_audio_simple_dec_info_t *info)
{
    if (p->speaker_open && p->rate == info->sample_rate) {
        return true;
    }
    speaker_close(s, p);
    esp_codec_dev_sample_info_t sample = {
        .sample_rate = info->sample_rate,
        .bits_per_sample = 16,
        .channel = 2, /* Stereo I2S frame carrying the mono mix on both sides. */
        .channel_mask = 0,
    };
    if (esp_codec_dev_open(s->speaker, &sample) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "speaker open failed");
        return false;
    }
    p->applied_volume = atomic_load(&s->volume);
    (void)esp_codec_dev_set_out_vol(s->speaker, p->applied_volume);
    p->speaker_open = true;
    p->rate = info->sample_rate;
    ESP_LOGI(TAG, "speaker open: %u Hz, decoded channels=%u", (unsigned)info->sample_rate,
             (unsigned)info->channel);
    log_heap("after speaker open");
    return true;
}

/* Mix the decoded PCM down to mono in place and write it as a stereo frame. */
static void play_pcm(struct app_stream *s, int16_t *pcm, uint32_t bytes, uint8_t channels)
{
    int16_t *out = pcm;
    uint32_t frames;
    if (channels >= 2) {
        frames = bytes / (2 * sizeof(int16_t));
        /* Same-size in place: both channels are read before either is overwritten. */
        for (uint32_t i = 0; i < frames; i++) {
            const int32_t mono = ((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2;
            pcm[2 * i] = (int16_t)mono;
            pcm[2 * i + 1] = (int16_t)mono;
        }
    } else {
        frames = bytes / sizeof(int16_t);
        /* Mono -> stereo needs room: the PCM buffer holds 2x a mono frame. */
        for (int64_t i = (int64_t)frames - 1; i >= 0; i--) {
            out[2 * i] = pcm[i];
            out[2 * i + 1] = pcm[i];
        }
        bytes = frames * 2 * sizeof(int16_t);
    }
    (void)esp_codec_dev_write(s->speaker, pcm, (int)bytes);
}

static bool pcm_grow(player_t *p, uint32_t needed)
{
    uint8_t *bigger = heap_caps_realloc(p->pcm, needed, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!bigger) {
        return false;
    }
    p->pcm = bigger;
    p->pcm_size = needed;
    return true;
}

/* Decode everything in [data, data+len). Returns false when the decoder needs a reset. */
static bool decode_chunk(struct app_stream *s, player_t *p, uint8_t *data, uint32_t len)
{
    esp_audio_simple_dec_raw_t raw = {.buffer = data, .len = len};
    while (raw.len > 0) {
        esp_audio_simple_dec_out_t out = {.buffer = p->pcm, .len = p->pcm_size};
        const esp_audio_err_t err = esp_audio_simple_dec_process(p->dec, &raw, &out);
        if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            if (!pcm_grow(p, out.needed_size)) {
                return false;
            }
            continue;
        }
        if (err != ESP_AUDIO_ERR_OK) {
            ESP_LOGW(TAG, "decode error %d; resync", (int)err);
            return false;
        }
        if (out.decoded_size > 0) {
            esp_audio_simple_dec_info_t info = {0};
            if (esp_audio_simple_dec_get_info(p->dec, &info) != ESP_AUDIO_ERR_OK ||
                !speaker_open_for(s, p, &info)) {
                return false;
            }
            play_pcm(s, (int16_t *)p->pcm, out.decoded_size, info.channel);
        }
        if (raw.consumed == 0) {
            break; /* Needs more data. */
        }
        raw.buffer += raw.consumed;
        raw.len -= raw.consumed;
    }
    return true;
}

static void log_stats(struct app_stream *s, const player_t *p)
{
    ESP_LOGI(TAG, "stats: buffered=%uB rate=%uHz rx=%uB reconnects=%u underruns=%u",
             (unsigned)ring_fill(s), (unsigned)p->rate, (unsigned)atomic_load(&s->rx_bytes),
             (unsigned)atomic_load(&s->reconnects), (unsigned)atomic_load(&s->underruns));
    log_heap("playing");
}

/* Report an audio-side state once per change instead of once per chunk. */
static void audio_report(struct app_stream *s, app_radio_state_t *shown, app_radio_state_t state)
{
    if (atomic_exchange(&s->resync_ui, false)) {
        *shown = APP_RADIO_STATE_CONNECTING; /* The net task changed the UI: announce again. */
    }
    if (*shown != state && !atomic_load(&s->net_down)) {
        *shown = state;
        report(s, state);
    }
}

static void audio_session(struct app_stream *s, player_t *p, uint32_t generation)
{
    app_radio_state_t shown = APP_RADIO_STATE_CONNECTING;
    ring_flush(s);
    if (!decoder_open(p)) {
        fail_session(s, generation);
        return;
    }
    bool playing = false;
    int64_t last_data_us = esp_timer_get_time();
    int64_t last_stats_us = last_data_us;
    uint32_t need_fill = PREBUFFER_BYTES;
    uint32_t handled = atomic_load(&s->discontinuity_ack);

    while (session_live(s, generation)) {
        const int volume = atomic_load(&s->volume);
        if (p->speaker_open && volume != p->applied_volume) {
            (void)esp_codec_dev_set_out_vol(s->speaker, volume);
            p->applied_volume = volume;
        }
        const uint32_t requested = atomic_load(&s->discontinuity_req);
        if (requested != handled) {
            /* A new connection is about to feed the ring: drop the old tail (it may end
             * inside a frame) and start the decoder clean. The net task is waiting for
             * the ack and pushes nothing until it arrives. */
            ring_flush(s);
            player_reset(s, p);
            if (!decoder_open(p)) {
                fail_session(s, generation);
                return;
            }
            playing = false;
            need_fill = PREBUFFER_BYTES;
            last_data_us = esp_timer_get_time();
            handled = requested;
            atomic_store(&s->discontinuity_ack, requested);
            ESP_LOGI(TAG, "new stream: decoder restarted");
        }
        if (!playing) {
            if (ring_fill(s) >= need_fill) {
                playing = true;
                audio_report(s, &shown, APP_RADIO_STATE_PLAYING);
            } else {
                audio_report(s, &shown, APP_RADIO_STATE_BUFFERING);
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
        }
        size_t got = 0;
        uint8_t *item = xRingbufferReceiveUpTo(s->ring, &got, pdMS_TO_TICKS(100), READ_CHUNK);
        if (item) {
            last_data_us = esp_timer_get_time();
            const bool ok = decode_chunk(s, p, item, (uint32_t)got);
            vRingbufferReturnItem(s->ring, item);
            if (!ok) {
                player_reset(s, p);
                if (!decoder_open(p)) {
                    fail_session(s, generation);
                    return;
                }
            }
            audio_report(s, &shown, APP_RADIO_STATE_PLAYING);
        } else if ((esp_timer_get_time() - last_data_us) / 1000 > UNDERRUN_MS) {
            atomic_fetch_add(&s->underruns, 1);
            playing = false;
            need_fill = REBUFFER_BYTES;
            last_data_us = esp_timer_get_time();
            ESP_LOGW(TAG, "underrun; rebuffering");
        }
        if ((esp_timer_get_time() - last_stats_us) / 1000 > STATS_PERIOD_MS) {
            last_stats_us = esp_timer_get_time();
            log_stats(s, p);
        }
    }
}

static void audio_task(void *arg)
{
    struct app_stream *s = arg;
    player_t player = {0};
    player.pcm_size = PCM_BYTES;
    player.pcm = heap_caps_malloc(PCM_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s->speaker = bsp_audio_codec_speaker_init();
    if (!player.pcm || !s->speaker) {
        ESP_LOGE(TAG, "audio init failed (pcm=%d speaker=%d)", player.pcm != NULL, s->speaker != NULL);
        vTaskDelete(NULL);
        return;
    }
    /* The simple decoder wraps the common decoder registry: register both. */
    const esp_audio_err_t reg_dec = esp_audio_dec_register_default();
    const esp_audio_err_t reg_simple = esp_audio_simple_dec_register_default();
    if (reg_dec != ESP_AUDIO_ERR_OK || reg_simple != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "decoder registration failed (dec=%d simple=%d)", (int)reg_dec, (int)reg_simple);
    }

    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (atomic_load(&s->want)) {
            const uint32_t generation = atomic_load(&s->generation);
            audio_session(s, &player, generation);
            player_reset(s, &player);       /* Close the speaker the moment a session ends. */
            ring_flush(s);
            (void)ulTaskNotifyTake(pdTRUE, 0);
        }
        player_reset(s, &player);
    }
}

/* ----------------------------------------------------------------- create */

esp_err_t app_stream_create(app_radio_handle_t radio, app_stream_handle_t *out_handle)
{
    if (!radio || !out_handle) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;
    struct app_stream *s = calloc(1, sizeof(*s));
    if (!s) {
        return ESP_ERR_NO_MEM;
    }
    s->radio = radio;
    atomic_init(&s->want, false);
    atomic_init(&s->station, DEFAULT_STATION);
    atomic_init(&s->volume, DEFAULT_VOLUME_PERCENT);
    atomic_init(&s->generation, 0);
    atomic_init(&s->net_down, true);
    atomic_init(&s->resync_ui, false);
    atomic_init(&s->discontinuity_req, 0);
    atomic_init(&s->discontinuity_ack, 0);
    atomic_init(&s->reconnects, 0);
    atomic_init(&s->underruns, 0);
    atomic_init(&s->rx_bytes, 0);
    s->ring = xRingbufferCreateWithCaps(RING_BYTES, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM);
    if (!s->ring) {
        free(s);
        return ESP_ERR_NO_MEM;
    }
    /* Connect now so the first PLAY (and the program info it triggers) does not wait for Wi-Fi.
     * Not fatal: with no saved Wi-Fi settings the net task reports it again on PLAY. This runs
     * before the tasks exist, so it cannot race with their own app_wifi_start() call. */
    const esp_err_t wifi_err = app_wifi_start();
    if (wifi_err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi pre-connect skipped (%s)", esp_err_to_name(wifi_err));
    }
    if (xTaskCreate(audio_task, "radio_audio", 8192, s, 6, &s->audio_task) != pdPASS ||
        xTaskCreate(net_task, "radio_net", 8192, s, 5, &s->net_task) != pdPASS) {
        /* A started task keeps using s; report failure but never free live state. */
        ESP_LOGE(TAG, "task creation failed");
        return ESP_ERR_NO_MEM;
    }
    *out_handle = s;
    return ESP_OK;
}
