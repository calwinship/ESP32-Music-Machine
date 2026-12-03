// UART link to the ESP32-U4WDH, which sends our audio to a Bluetooth speaker (protocol: logic/chip_link.h).
// See esp32_link.c. The audio functions are for the player task only (through audio_out.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "logic/chip_link.h"

// Starts the link task (connects, keeps the link alive, reconnects). Call once.
void esp32_link_start(void);
// True while the link is up and the ESP32 reports a speaker streaming (fresh status).
bool esp32_link_speaker_ready(void);
// Sends n mono samples at CHIP_LINK_AUDIO_RATE with the output gain applied; blocks for flow control.
// False if the speaker stopped taking audio (link down, speaker gone, or no room for a while).
bool esp32_link_audio_write(const int16_t *pcm, uint32_t n, uint16_t gain_q15);
// Drops what the ESP32 has buffered (it fades out). Returns how many samples we had sent that were not played yet
// (from the latest status), so the player can step back by that much.
uint32_t esp32_link_audio_flush(void);
// Samples sent but not played yet (from the latest status; 0 if none). Player task only.
uint32_t esp32_link_unplayed(void);
// End of the audio for now: the ESP32 plays out its buffer, then idles (not an underrun).
void esp32_link_audio_drain(void);
// Times the speaker buffer ran empty while playing (monotonic, summed over ESP32 restarts).
uint32_t esp32_link_underruns(void);

// ---- Audio output page (UI task): state and requests (sent by the link task within ~20 ms) ----------------------------
typedef struct {
    bool link_up;                 // the ESP32 answers (fresh status)
    uint32_t flags;               // CHIP_LINK_FLAG_*
    uint32_t speaker;             // CHIP_LINK_SPEAKER_*
    bool have_current;            // the ESP32 has said which speaker is chosen
    chip_link_device_t current;   // name "" if none chosen (or if it has no name yet)
} esp32_speaker_info_t;

void esp32_link_speaker_info(esp32_speaker_info_t *out);
void esp32_link_speaker_set_on(bool on);
// Starts a scan (about 10 s); clears the previous results.
void esp32_link_scan(void);
// Devices found so far (up to max); *done once the scan has ended.
uint32_t esp32_link_scan_results(chip_link_device_t *out, uint32_t max, bool *done);
// Remembered devices, newest first (out has room for CHIP_LINK_KNOWN_MAX); returns the count (0 until reported).
uint32_t esp32_link_known(chip_link_device_t *out);
// Use this device (found by a scan, or remembered) from now on; turns Bluetooth output on.
void esp32_link_choose(const chip_link_device_t *d);
