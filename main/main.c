// SPDX-License-Identifier: Apache-2.0
#include <stdlib.h>
#include <time.h>

#include "app_config.h"
#include "app_display.h"
#include "app_radio.h"
#include "esp_heap_caps.h"
#include "app_stream.h"
#include "bsp/button.h"
#include "bsp/display.h"
#include "bsp/esp_mosaico.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "iris_ota_support.h"
#include "iris_screen_mirror.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "ui_bundle.h"

static const char *TAG = "stream_radio";

/* The composition root retains owned handles, never controller internals. */
static struct {
    esp_gsp_handle_t ui;
    app_radio_handle_t controller;
    app_stream_handle_t player;
} application;

/* These run on the GSP render task: hand the request to the player and return. */
static void on_play(int station, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "play: station %d", station);
    app_stream_play(application.player, station);
}

static void on_stop(void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "stop");
    app_stream_stop(application.player);
}

static void on_volume(int percent, void *ctx)
{
    (void)ctx;
    app_stream_set_volume(application.player, percent);
}


/* The last station is remembered in this app's own NVS namespace. */
#define STATION_NAMESPACE "stream_radio"
#define STATION_KEY "station"

static int saved_station(void)
{
    nvs_handle_t handle;
    uint8_t station = 0;
    if (nvs_open(STATION_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_u8(handle, STATION_KEY, &station) != ESP_OK) {
            station = 0;
        }
        nvs_close(handle);
    }
    return station; /* app_radio falls back to the first station when out of range */
}

/* Runs on the GSP render task once a swipe has settled; one small NVS write. */
static void on_station(int station, void *ctx)
{
    (void)ctx;
    nvs_handle_t handle;
    if (nvs_open(STATION_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        (void)nvs_set_u8(handle, STATION_KEY, (uint8_t)station);
        (void)nvs_commit(handle);
        nvs_close(handle);
    }
}

/* Panel brightness: Vibe Mode keeps the user's level in sysmeta (read-only here). */
#define VIBE_PREFS_PARTITION "sysmeta"
#define BRIGHTNESS_FALLBACK 80
#define BRIGHTNESS_LOCKED 20

static int saved_brightness(void)
{
    nvs_handle_t handle;
    uint32_t value = BRIGHTNESS_FALLBACK;
    if (nvs_open_from_partition(VIBE_PREFS_PARTITION, "vibe_prefs", NVS_READONLY, &handle) == ESP_OK) {
        uint32_t stored = 0;
        if (nvs_get_u32(handle, "brightness", &stored) == ESP_OK && stored >= 20 && stored <= 100) {
            value = stored;
        }
        nvs_close(handle);
    }
    return (int)value;
}

/* Runs on the GSP render task. The lock screen starts at the user's brightness and dims
 * after a few seconds; a touch brings the brightness back. */
static void set_brightness(int percent)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(bsp_display_brightness_set(percent));
}

static void on_lock(bool locked, void *ctx)
{
    (void)locked;
    (void)ctx;
    set_brightness(saved_brightness());
}

static void on_dim(bool dimmed, void *ctx)
{
    (void)ctx;
    const int saved = saved_brightness();
    set_brightness(dimmed ? (saved < BRIGHTNESS_LOCKED ? saved : BRIGHTNESS_LOCKED) : saved);
}

/* AI button: lock or unlock the screen. Fires on release. */
static void on_ai_button(void *button, void *ctx)
{
    (void)button;
    (void)ctx;
    const bool lock = app_radio_toggle_lock(application.controller);
    ESP_LOGI(TAG, "AI button: %s", lock ? "lock" : "unlock");
}

/* Boot button: stop playback and return to Vibe Mode. Fires on release. */
static void on_boot_button(void *button, void *ctx)
{
    (void)button;
    (void)ctx;
    ESP_LOGI(TAG, "Boot button: returning to Vibe Mode");
    app_stream_stop(application.player);
    const esp_err_t err = iris_ota_support_enter_recovery();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Vibe Mode request failed: %s (0x%x)", esp_err_to_name(err), err);
    }
}

static void buttons_start(void)
{
    button_handle_t buttons[BSP_BUTTON_NUM] = {0};
    int count = 0;
    esp_err_t err = bsp_iot_button_create(buttons, &count, BSP_BUTTON_NUM);
    if (err == ESP_OK) {
        err = iot_button_register_cb(buttons[BSP_BUTTON_AI], BUTTON_SINGLE_CLICK, NULL, on_ai_button, NULL);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AI button unavailable (%s)", esp_err_to_name(err));
    }
    /* The BSP creates only the AI button; the Boot button (GPIO61) is wired here. */
    const button_config_t common = {0};
    const button_gpio_config_t boot = {.gpio_num = BSP_BUTTON_BOOT_GPIO, .active_level = BSP_BUTTON_ACTIVE_LEVEL,
                                       .enable_power_save = false, .disable_pull = false};
    button_handle_t boot_button = NULL;
    err = iot_button_new_gpio_device(&common, &boot, &boot_button);
    if (err == ESP_OK) {
        err = iot_button_register_cb(boot_button, BUTTON_SINGLE_CLICK, NULL, on_boot_button, NULL);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Boot button unavailable (%s)", esp_err_to_name(err));
    }
}

static void log_heap(const char *tag)
{
    ESP_LOGI(TAG, "heap %s: internal free=%u largest=%u | dma free=%u largest=%u | psram free=%u largest=%u", tag,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

void app_main(void)
{
    /* The lock screen shows Korea Standard Time. */
    setenv("TZ", "KST-9", 1);
    tzset();
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    ESP_ERROR_CHECK(nvs_flash_init());
    /* Recovery must remain reachable even when the UI bundle cannot be loaded. */
    iris_ota_support_start();

    /* Provision shared credentials in Vibe Mode; consume them through app_config.
     * This example reads saved configuration. Networking owns connection policy. */
    app_config_wifi_t wifi;
    const esp_err_t wifi_err = app_config_load_wifi(&wifi);
    if (wifi_err == ESP_OK) {
        ESP_LOGI(TAG, "Shared Wi-Fi configuration available");
        /* A device networking component can consume wifi here before it is cleared. */
    } else if (wifi_err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "Wi-Fi unconfigured; set it up in Vibe Mode");
    } else {
        ESP_LOGW(TAG, "Shared Wi-Fi configuration unavailable (%s); check Vibe Mode settings",
                 esp_err_to_name(wifi_err));
    }
    mbedtls_platform_zeroize(&wifi, sizeof(wifi));

    esp_gsp_config_t config;
    const esp_err_t err = ui_bundle_open(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GSP UI unavailable (0x%x); Recovery RPC remains active", err);
        return;
    }
    esp_gsp_esp_lcd_config_t display;
    const esp_err_t display_err = app_display_init(&display);
    if (display_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (0x%x); Recovery RPC remains active", display_err);
        return;
    }
    log_heap("before-ui");
    const esp_err_t mirror_err = iris_screen_mirror_init();
    if (mirror_err != ESP_OK) {
        ESP_LOGE(TAG, "mirror init failed: %s (0x%x)", esp_err_to_name(mirror_err), mirror_err);
        return;
    }
    const esp_err_t gsp_err = esp_gsp_esp_lcd_start(&config, &display, &application.ui);
    if (gsp_err != ESP_OK) {
        ESP_LOGE(TAG, "GSP start failed: %s (0x%x)", esp_err_to_name(gsp_err), gsp_err);
        return;
    }
    ESP_ERROR_CHECK(iris_screen_mirror_attach(application.ui));
    log_heap("after-ui");
    const app_radio_actions_t actions = {
        .on_play = on_play, .on_stop = on_stop, .on_station = on_station, .initial_station = saved_station(),
        .on_volume = on_volume, .on_lock = on_lock, .on_dim = on_dim};
    const esp_gsp_err_t radio_err = app_radio_create(application.ui, &actions, &application.controller);
    if (radio_err != ESP_GSP_OK) {
        ESP_LOGE(TAG, "radio controller failed: GSP error %d; Recovery RPC remains active", (int)radio_err);
        return;
    }
    /* The player reports into the controller; a toggle before this point is ignored. */
    ESP_ERROR_CHECK_WITHOUT_ABORT(app_stream_create(application.controller, &application.player));
    /* GSP retains the callback context. Device UI/controller live until reboot;
     * teardown requires quiescing GSP before app_radio_destroy(), then closing UI. */
    buttons_start();
    log_heap("after-app");
    ESP_LOGI(TAG, "GSP radio UI ready");
}
