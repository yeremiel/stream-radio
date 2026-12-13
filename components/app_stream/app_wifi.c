// SPDX-License-Identifier: Apache-2.0
// Wi-Fi station owned by the radio. Credentials come from Vibe Mode's shared
// configuration, are kept in RAM only, and are never logged.

#include "app_wifi.h"

#include <string.h>

#include "app_config.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/event_groups.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

static const char *TAG = "app_wifi";

#define CONNECTED_BIT BIT0

static struct {
    EventGroupHandle_t events;
    bool started;
    bool sntp_started;
} wifi;

/* The lock screen shows the wall clock, so keep it in sync once we are online. */
static void start_time_sync(void)
{
    if (wifi.sntp_started) {
        return;
    }
    const esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    const esp_err_t err = esp_netif_sntp_init(&config);
    if (err == ESP_OK) {
        wifi.sntp_started = true;
    } else {
        ESP_LOGW(TAG, "time sync unavailable (%s)", esp_err_to_name(err));
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        (void)esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(wifi.events, CONNECTED_BIT);
        ESP_LOGW(TAG, "disconnected; reconnecting");
        (void)esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(wifi.events, CONNECTED_BIT);
        ESP_LOGI(TAG, "connected");
        start_time_sync();
    }
}

static esp_err_t init_stack(void)
{
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) { /* Iris may own the loop. */
        return err;
    }
    if (!esp_netif_create_default_wifi_sta()) {
        return ESP_ERR_NO_MEM;
    }
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL);
    if (err != ESP_OK) {
        return err;
    }
    return esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL);
}

esp_err_t app_wifi_start(void)
{
    if (wifi.started) {
        return ESP_OK;
    }
    app_config_wifi_t creds;
    esp_err_t err = app_config_load_wifi(&creds);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Wi-Fi is not configured; set it up in Vibe Mode");
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "saved Wi-Fi settings unusable (%s)", esp_err_to_name(err));
        return err;
    }

    wifi.events = xEventGroupCreate();
    if (!wifi.events) {
        mbedtls_platform_zeroize(&creds, sizeof(creds));
        return ESP_ERR_NO_MEM;
    }
    err = init_stack();
    if (err == ESP_OK) {
        wifi_config_t config = {0};
        strlcpy((char *)config.sta.ssid, creds.ssid, sizeof(config.sta.ssid));
        strlcpy((char *)config.sta.password, creds.password, sizeof(config.sta.password));
        /* An explicitly empty password means an open network. */
        config.sta.threshold.authmode = creds.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
        if (err == ESP_OK) {
            err = esp_wifi_set_mode(WIFI_MODE_STA);
        }
        if (err == ESP_OK) {
            err = esp_wifi_set_config(WIFI_IF_STA, &config);
        }
        mbedtls_platform_zeroize(&config, sizeof(config));
    }
    mbedtls_platform_zeroize(&creds, sizeof(creds));
    if (err == ESP_OK) {
        (void)esp_wifi_set_ps(WIFI_PS_NONE); /* USB-powered: favor stream stability. */
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi start failed (%s)", esp_err_to_name(err));
        return err;
    }
    wifi.started = true;
    return ESP_OK;
}

bool app_wifi_wait_connected(TickType_t timeout)
{
    if (!wifi.started) {
        return false;
    }
    return (xEventGroupWaitBits(wifi.events, CONNECTED_BIT, pdFALSE, pdTRUE, timeout) &
            CONNECTED_BIT) != 0;
}

bool app_wifi_is_connected(void)
{
    return wifi.started && (xEventGroupGetBits(wifi.events) & CONNECTED_BIT) != 0;
}
