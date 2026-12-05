idf_component_register(
    SRCS "main.c" "link.c" "bt_source.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES logic bt nvs_flash esp_driver_gpio esp_driver_uart esp_timer esp_hw_support)
# ./flash-esp32 --sleep-test: the light-sleep de-risk test instead of the app (main.c, docs/plan-backlog.md §6)
if("$ENV{KNOB_SLEEP_TEST}" STREQUAL "1")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE KNOB_SLEEP_TEST=1)
endif()
