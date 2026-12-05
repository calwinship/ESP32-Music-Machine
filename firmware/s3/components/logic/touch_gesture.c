#include "logic/touch_gesture.h"

#include <stdlib.h>

void touch_gesture_init(touch_gesture_t *g)
{
    *g = (touch_gesture_t){0};
}

static tg_event_t released(touch_gesture_t *g, uint32_t now_ms)
{
    touch_gesture_t t = *g;
    g->down = g->dragging = g->long_sent = false;   // the rest stays readable until the next press
    g->t_last = now_ms;
    if (!t.down) {
        return TG_NONE;
    }
    if (!t.dragging) {
        return t.long_sent || now_ms - t.t0 >= TG_LONG_MS ? TG_CANCEL : TG_TAP;
    }
    int32_t d = t.vertical ? t.y - t.y0 : t.x - t.x0;
    int32_t v = t.vertical ? t.vy : t.vx;
    bool swipe = abs(d) >= TG_SWIPE_DIST ||
                 (abs(d) >= TG_FLICK_DIST && abs(v) >= TG_FLICK_V && (v > 0) == (d > 0));
    if (!swipe) {
        return TG_CANCEL;
    }
    if (t.vertical) {
        return d > 0 ? TG_SWIPE_DOWN : TG_SWIPE_UP;
    }
    return d > 0 ? TG_SWIPE_RIGHT : TG_SWIPE_LEFT;
}

tg_event_t touch_gesture_update(touch_gesture_t *g, bool pressed, int16_t x, int16_t y, uint32_t now_ms)
{
    if (!pressed) {
        return released(g, now_ms);
    }
    if (!g->down) {
        touch_gesture_init(g);
        g->down = true;
        g->x0 = g->x = x;
        g->y0 = g->y = y;
        g->t0 = g->t_last = now_ms;
        return TG_PRESS;
    }
    uint32_t dt = now_ms - g->t_last;
    if (dt > 0) {   // velocity: half the old estimate, half the latest step (as swipe_back)
        g->vx = (g->vx + (int32_t)(x - g->x) * 1000 / (int32_t)dt) / 2;
        g->vy = (g->vy + (int32_t)(y - g->y) * 1000 / (int32_t)dt) / 2;
        g->t_last = now_ms;
    }
    g->x = x;
    g->y = y;
    if (g->dragging) {
        return TG_NONE;
    }
    int32_t dx = x - g->x0, dy = y - g->y0;
    if (abs(dx) >= TG_SLOP || abs(dy) >= TG_SLOP) {
        if (g->long_sent) {
            return TG_NONE;   // moved after a long press: still that long press, never a swipe
        }
        g->dragging = true;
        g->vertical = abs(dy) > abs(dx);
        return TG_DRAG;
    }
    if (!g->long_sent && now_ms - g->t0 >= TG_LONG_MS) {
        g->long_sent = true;
        return TG_LONG;
    }
    return TG_NONE;
}

const char *tg_event_name(tg_event_t e)
{
    static const char *const k[] = {"none", "press", "drag", "long", "tap", "swipe up", "swipe down", "swipe left",
                                    "swipe right", "cancel"};
    return (unsigned)e < sizeof(k) / sizeof(k[0]) ? k[e] : "?";
}
