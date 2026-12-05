#include "logic/swipe_back.h"

#include <stdlib.h>

void swipe_back_init_dir(swipe_back_t *s, swipe_back_dir_t dir)
{
    *s = (swipe_back_t){.dir = dir};
}

void swipe_back_init(swipe_back_t *s)
{
    swipe_back_init_dir(s, SWIPE_BACK_RIGHT);
}

swipe_back_event_t swipe_back_update(swipe_back_t *s, bool pressed, int16_t x, int16_t y, uint32_t now_ms)
{
    swipe_back_dir_t dir = s->dir;
    if (!pressed) {
        bool was = s->down && s->tracking;
        bool go = s->offset >= SWIPE_BACK_DISTANCE || (s->offset >= SWIPE_BACK_FLICK_MIN && s->v >= SWIPE_BACK_FLICK_V);
        swipe_back_init_dir(s, dir);
        return !was ? SWIPE_BACK_IDLE : go ? SWIPE_BACK_GO : SWIPE_BACK_CANCEL;
    }
    // f: how far along the back direction, c: across it
    int16_t f = dir == SWIPE_BACK_RIGHT ? x : dir == SWIPE_BACK_DOWN ? y : (int16_t)-y;
    int16_t c = dir == SWIPE_BACK_RIGHT ? y : x;
    if (!s->down) {
        swipe_back_init_dir(s, dir);
        s->down = true;
        s->f0 = s->f_last = f;
        s->c0 = c;
        s->t_last = now_ms;
        return SWIPE_BACK_IDLE;
    }
    if (s->blocked) {
        return SWIPE_BACK_IDLE;
    }
    int32_t df = f - s->f0, dc = c - s->c0;
    uint32_t dt = now_ms - s->t_last;
    if (dt > 0) {   // velocity: half the old estimate, half the latest step
        int32_t step = (int32_t)(f - s->f_last) * 1000 / (int32_t)dt;
        s->v = (s->v + step) / 2;
        s->f_last = f;
        s->t_last = now_ms;
    }
    if (!s->decided) {
        if (abs(df) < SWIPE_BACK_SLOP && abs(dc) < SWIPE_BACK_SLOP) {
            return SWIPE_BACK_IDLE;
        }
        s->decided = true;
        s->tracking = df > 0 && df > abs(dc);   // in the back direction more than across it
        if (!s->tracking) {
            return SWIPE_BACK_IDLE;
        }
        s->offset = df;
        return SWIPE_BACK_STARTED;
    }
    if (!s->tracking) {
        return SWIPE_BACK_IDLE;
    }
    s->offset = df > 0 ? df : 0;
    return SWIPE_BACK_DRAGGING;
}
