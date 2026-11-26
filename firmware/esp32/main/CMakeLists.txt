idf_component_register(
    SRCS "main.c" "link.c" "bt_source.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES logic bt nvs_flash esp_driver_gpio esp_driver_uart esp_timer)
