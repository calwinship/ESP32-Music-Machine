// What one touch on a screen without scrolling means: tap, long press, or a swipe in one of four directions.
// Plain C, host-tested (tests/host/test_touch_gesture.c). The UI feeds it the raw touch point every poll (20 ms).
//
// Why our own and not LVGL's gesture events (docs/plan-backlog.md §2): LVGL only counts samples that move at least
// 3 px per read, so a slow swipe never becomes a gesture; it still sends a click on release; and its long press
// ignores movement. So a slow swipe used to play/pause or start volume mode. The rule here:
//   - nothing happens on press;
//   - within TG_SLOP px of where it started a touch is a tap or (held TG_LONG_MS) a long press;
//   - once it moves past TG_SLOP it is a drag, never a tap or long press again; its axis is fixed then (whichever of
//     |dx|, |dy| is larger);
//   - a drag is decided on release: a swipe if it went TG_SWIPE_DIST px along its axis, or TG_FLICK_DIST px at
//     TG_FLICK_V px/s or faster; otherwise nothing.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TG_SLOP       12     // px: same tap slop as the tune list and swipe_back
#define TG_LONG_MS    400    // LVGL's long-press time (volume mode has used it since 2026-11-15)
#define TG_SWIPE_DIST 60     // px along the axis: a swipe however slow (a sixth of the 360 px screen)
#define TG_FLICK_DIST 30     // px: a shorter drag is still a swipe if it is quick ...
#define TG_FLICK_V    400    // ... px/s along the axis at release

typedef enum {
    TG_NONE,
    TG_PRESS,          // the touch started (for waking the screen; nothing else should act on it)
    TG_DRAG,           // it moved past the slop: from now on not a tap (stop LVGL's click: lv_indev_wait_release)
    TG_LONG,           // held TG_LONG_MS without moving: sent once, while still held
    TG_TAP,            // released: a tap at (x0, y0)
    TG_SWIPE_UP,       // released: finger moved up
    TG_SWIPE_DOWN,     // released: finger moved down
    TG_SWIPE_LEFT,
    TG_SWIPE_RIGHT,
    TG_CANCEL,         // released: a drag too short or slow to be a swipe, or released after a long press
} tg_event_t;

typedef struct {
    bool down;
    bool dragging;
    bool vertical;       // axis of the drag
    bool long_sent;
    int16_t x0, y0;      // where the touch started (still valid after the release event: where a tap was)
    int16_t x, y;        // last point while pressed
    uint32_t t0, t_last; // press time; last sample (after release: the release time)
    int32_t vx, vy;      // px/s, smoothed
} touch_gesture_t;

void touch_gesture_init(touch_gesture_t *g);
// One touch sample: pressed or not, the point (ignored when not pressed), the time.
tg_event_t touch_gesture_update(touch_gesture_t *g, bool pressed, int16_t x, int16_t y, uint32_t now_ms);
const char *tg_event_name(tg_event_t e);

#ifdef __cplusplus
}
#endif
