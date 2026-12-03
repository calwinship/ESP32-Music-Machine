#include "logic/swipe_back.h"

#include <stdlib.h>

void swipe_back_init(swipe_back_t *s)
{
    *s = (swipe_back_t){0};
}

swipe_back_event_t swipe_back_update(swipe_back_t *s, bool pressed, int16_t x, int16_t y, uint32_t now_ms)
{
    if (!pressed) {
        bool was = s->down && s->tracking;
        bool go = s->offset >= SWIPE_BACK_DISTANCE || (s->offset >= SWIPE_BACK_FLICK_MIN && s->v >= SWIPE_BACK_FLICK_V);
        swipe_back_init(s);
        return !was ? SWIPE_BACK_IDLE : go ? SWIPE_BACK_GO : SWIPE_BACK_CANCEL;
    }
    if (!s->down) {
        swipe_back_init(s);
        s->down = true;
        s->x0 = s->x_last = x;
        s->y0 = y;
        s->t_last = now_ms;
        return SWIPE_BACK_IDLE;
    }
    int32_t dx = x - s->x0, dy = y - s->y0;
    uint32_t dt = now_ms - s->t_last;
    if (dt > 0) {   // velocity: half the old estimate, half the latest step
        int32_t step = (int32_t)(x - s->x_last) * 1000 / (int32_t)dt;
        s->v = (s->v + step) / 2;
        s->x_last = x;
        s->t_last = now_ms;
    }
    if (!s->decided) {
        if (abs(dx) < SWIPE_BACK_SLOP && abs(dy) < SWIPE_BACK_SLOP) {
            return SWIPE_BACK_IDLE;
        }
        s->decided = true;
        s->tracking = dx > 0 && dx > abs(dy);   // rightwards more than up/down
        if (!s->tracking) {
            return SWIPE_BACK_IDLE;
        }
        s->offset = dx;
        return SWIPE_BACK_STARTED;
    }
    if (!s->tracking) {
        return SWIPE_BACK_IDLE;
    }
    s->offset = dx > 0 ? dx : 0;
    return SWIPE_BACK_DRAGGING;
}
