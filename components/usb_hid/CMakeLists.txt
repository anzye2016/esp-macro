idf_component_register(
    SRCS "usb_hid.c"
    INCLUDE_DIRS "."
    REQUIRES
        espressif__esp_tinyusb
        esp_rom
)
