// Bluetooth A2DP source to the speaker chosen on the S3 (see bt_source.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "logic/chip_link.h"

// Starts the Bluetooth stack and a task that keeps the chosen speaker connected and streaming. NVS must be up.
esp_err_t bt_source_start(void);

// Audio from the S3 (link.c), into the buffer the speaker plays from (logic/audio_ring.h). Safe from any task.
void bt_audio_write(uint32_t index, const int16_t *pcm, uint32_t n);
void bt_audio_flush(uint32_t index);
void bt_audio_drain(void);
// Buffer and speaker state for the S3's 's' status frame.
void bt_status(chip_link_status_t *st);
// The chosen speaker (all zero if none), for the 'i' frame.
void bt_info(chip_link_device_t *out);
// The remembered devices, newest first (out has room for CHIP_LINK_KNOWN_MAX), for the 'k' frame. Returns the count.
uint32_t bt_known(chip_link_device_t *out);

// Commands from the S3 (logic/chip_link.h 'O', 'S', 'C'); queued, safe from any task.
void bt_cmd_on(bool on);
void bt_cmd_scan(void);
void bt_cmd_choose(const chip_link_device_t *d);
