// UART link to the ESP32-U4WDH, which sends our audio to a Bluetooth speaker (protocol: logic/chip_link.h).
// See esp32_link.c. The audio functions are for the player task only (through audio_out.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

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
