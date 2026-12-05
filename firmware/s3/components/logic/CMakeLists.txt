# Pure C logic: no ESP-IDF dependencies, so it also builds and runs on the host (tests/host/).
idf_component_register(
    SRCS "knob.c" "cst816.c" "tune_index.c" "playback.c" "controls.c" "battery.c" "look.c" "link.c" "chip_link.c" "audio_ring.c" "swipe_back.c" "list_wrap.c" "program.c" "touch_gesture.c" "prefs.c" "screen.c"
    INCLUDE_DIRS "include")
