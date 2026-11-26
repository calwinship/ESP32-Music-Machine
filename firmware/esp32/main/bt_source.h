// Bluetooth A2DP source to one speaker (see bt_source.c).
#pragma once
#include "esp_err.h"

// Speaker to connect to, by its Bluetooth name. Hard-coded for step 2 (the user's speaker); step 4 makes it a choice.
#define BT_SPEAKER_NAME "J33"

// Starts the Bluetooth stack and a task that finds BT_SPEAKER_NAME, connects and streams. NVS must be up.
esp_err_t bt_source_start(void);
