// Audio buffer between the S3's 'A' frames and the Bluetooth sender on the ESP32 (logic/chip_link.h). Plain C,
// host-tested (tests/host/test_audio_ring.c). Not thread-safe: the caller locks (writer = link task, reader = the
// Bluetooth stack's data callback).
//
// Mono samples in, stereo frames out (the same sample on both channels). Behaviour:
//  - idle until `prebuffer` samples are buffered, then playing; silence while idle (not an underrun)
//  - playing and the buffer runs empty: one underrun, a short fade-out from the last sample, then idle again
//  - flush (pause / seek / tune change): drop everything, fade out from the last sample, idle
//  - drain (end of a tune): play everything out, then idle without counting an underrun
//  - samples are numbered by the S3 (index); a jump forward = a lost frame (counted, skipped); stale ones are dropped
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_RING_FADE 220   // fade-out length after a flush or an underrun: 5 ms at 44.1 kHz

typedef struct {
    int16_t *buf;
    uint32_t cap;          // samples
    uint32_t prebuffer;
    uint32_t head;         // buf position of the next sample to play
    uint32_t count;        // samples buffered
    uint32_t end_index;    // S3 index just after the last buffered sample
    bool playing;
    bool draining;
    int16_t last;          // last sample played (start of a fade-out)
    uint32_t fade_left;    // fade-out samples still to play
    uint32_t underruns;
    uint32_t lost;         // samples skipped because frames went missing
    uint32_t dropped;      // samples dropped: buffer full or stale index (flow control should prevent both)
} audio_ring_t;

void audio_ring_init(audio_ring_t *r, int16_t *buf, uint32_t cap, uint32_t prebuffer);
// n mono samples numbered index, index + 1, ...
void audio_ring_write(audio_ring_t *r, uint32_t index, const int16_t *pcm, uint32_t n);
// Drop what is buffered (fade out from the last sample); the next write starts at index.
void audio_ring_flush(audio_ring_t *r, uint32_t index);
void audio_ring_drain(audio_ring_t *r);
// Fills `frames` stereo frames (2 * frames samples) into out.
void audio_ring_read_stereo(audio_ring_t *r, int16_t *out, uint32_t frames);
// S3 index of the next sample to be played.
uint32_t audio_ring_read_index(const audio_ring_t *r);

#ifdef __cplusplus
}
#endif
