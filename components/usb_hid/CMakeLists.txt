idf_component_register(
    SRCS "usb_hid.c"
    INCLUDE_DIRS "include"
    REQUIRES freertos esp_driver_gpio esp_timer soc log
    PRIV_REQUIRES usb nvs_flash
)
