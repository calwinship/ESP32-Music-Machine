// Bluetooth A2DP source to one speaker (see bt_source.c).
#pragma once
#include <stdint.h>

#include "esp_err.h"
#include "logic/chip_link.h"

// Speaker to connect to, by its Bluetooth name. Hard-coded for step 2 (the user's speaker); step 4 makes it a choice.
#define BT_SPEAKER_NAME "J33"

// Starts the Bluetooth stack and a task that finds BT_SPEAKER_NAME, connects and streams. NVS must be up.
esp_err_t bt_source_start(void);

// Audio from the S3 (link.c), into the buffer the speaker plays from (logic/audio_ring.h). Safe from any task.
void bt_audio_write(uint32_t index, const int16_t *pcm, uint32_t n);
void bt_audio_flush(uint32_t index);
void bt_audio_drain(void);
// Buffer and speaker state for the S3's 's' status frame.
void bt_status(chip_link_status_t *st);
