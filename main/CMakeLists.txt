idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        ws_proto
        usb_hid
        ota_update
        provisioning
        json
        driver
        esp_timer
        esp_wifi
        esp_netif
        nvs_flash
        esp_event
        espressif__esp_tinyusb
)
