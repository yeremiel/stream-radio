idf_component_register(SRCS "app_stream.c" "app_wifi.c"
    INCLUDE_DIRS "include"
    REQUIRES app_radio
    PRIV_REQUIRES app_config esp-mosaico-bsp espressif__esp_audio_codec espressif__esp_codec_dev
        esp_http_client esp-tls esp_wifi esp_event esp_netif esp_ringbuf esp_timer heap
        mbedtls nvs_flash freertos log)
