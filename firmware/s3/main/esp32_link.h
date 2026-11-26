// UART link to the ESP32-U4WDH (protocol: logic/chip_link.h). For now: a one-off link test at boot. See esp32_link.c.
#pragma once

// Starts the link test in its own task (it waits a few seconds first). Call once, after the player is up.
void esp32_link_start(void);
