# ESP32-U4WDH firmware (the board's second chip). Shares the pure-C logic component with firmware/s3.
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../s3/components/logic")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(knob_esp32)
