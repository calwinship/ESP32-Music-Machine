// Where the player's audio goes: the 3.5 mm jack (I2S, bsp_audio) or the Bluetooth speaker (through the ESP32,
// esp32_link). Player task only. The speaker is used whenever the ESP32 reports one streaming and the tunes are at
// its rate (44.1 kHz: the SD card; the built-in flash tunes are 32 kHz and stay on the jack).
#pragma once
#include <stdbool.h>
#include <stdint.h>

bool audio_out_init(uint32_t sample_rate);
// Mono samples (gain applied on the way out). Blocks while the output is full: this paces the player.
bool audio_out_write(const int16_t *pcm, uint32_t n);
// While paused/ended: n samples of silence on the jack, or just the time they would take on the speaker.
void audio_out_silence(uint32_t n);
bool audio_out_on_speaker(void);
// On the speaker only (no-op on the jack, where the player ramps itself):
// cut = drop the buffered audio now (pause, seek, tune change). Returns how many samples were dropped unplayed.
uint32_t audio_out_cut(void);
// drain = the tune ended: play out what is buffered.
void audio_out_drain(void);
// Samples written but not heard yet: on the speaker, what the ESP32 has not played; 0 on the jack (its 87 ms DMA
// buffer is not counted, as before).
uint32_t audio_out_unplayed(void);
// Underruns on either output (monotonic).
uint32_t audio_out_underruns(void);
