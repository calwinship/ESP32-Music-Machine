#include "logic/audio_ring.h"

#include <string.h>

void audio_ring_init(audio_ring_t *r, int16_t *buf, uint32_t cap, uint32_t prebuffer)
{
    memset(r, 0, sizeof(*r));
    r->buf = buf;
    r->cap = cap;
    r->prebuffer = prebuffer > cap ? cap : prebuffer;
}

static void start_fade(audio_ring_t *r)
{
    r->fade_left = r->last ? AUDIO_RING_FADE : 0;
}

void audio_ring_write(audio_ring_t *r, uint32_t index, const int16_t *pcm, uint32_t n)
{
    int32_t gap = (int32_t)(index - r->end_index);   // wrap-safe
    if (gap < 0) {                                    // older than what we have: stale, drop it all
        r->dropped += n;
        return;
    }
    r->lost += (uint32_t)gap;
    r->end_index = index;
    r->draining = false;
    for (uint32_t i = 0; i < n; i++) {
        if (r->count == r->cap) {
            r->dropped += n - i;
            r->end_index += n - i;   // keep the numbering in step with the S3
            break;
        }
        r->buf[(r->head + r->count) % r->cap] = pcm[i];
        r->count++;
        r->end_index++;
    }
}

void audio_ring_flush(audio_ring_t *r, uint32_t index)
{
    r->head = 0;
    r->count = 0;
    r->end_index = index;
    r->draining = false;
    if (r->playing) {
        start_fade(r);
    }
    r->playing = false;
}

void audio_ring_drain(audio_ring_t *r)
{
    r->draining = true;
}

void audio_ring_read_stereo(audio_ring_t *r, int16_t *out, uint32_t frames)
{
    for (uint32_t i = 0; i < frames; i++) {
        if (!r->playing && r->count > 0 && (r->count >= r->prebuffer || r->draining)) {
            r->playing = true;
            r->fade_left = 0;
        }
        int16_t v = 0;
        if (r->playing && r->count > 0) {
            v = r->buf[r->head];
            r->head = (r->head + 1) % r->cap;
            r->count--;
            r->last = v;
            if (r->count == 0) {
                if (!r->draining) {
                    r->underruns++;
                    start_fade(r);
                }
                r->playing = false;
                r->draining = false;
            }
        } else if (r->fade_left) {
            r->fade_left--;   // first fade sample already below `last`, the last one is 0
            v = (int16_t)((int32_t)r->last * (int32_t)r->fade_left / AUDIO_RING_FADE);
            if (!r->fade_left) {
                r->last = 0;
            }
        }
        out[2 * i] = v;
        out[2 * i + 1] = v;
    }
}

uint32_t audio_ring_read_index(const audio_ring_t *r)
{
    return r->end_index - r->count;
}
