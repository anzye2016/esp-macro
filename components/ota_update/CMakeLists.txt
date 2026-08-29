idf_component_register(
    SRCS "ota_update.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_http_client
        app_update
        esp_https_ota
        nvs_flash
        esp_wifi
        ws_proto
        espressif__esp_tinyusb
)
