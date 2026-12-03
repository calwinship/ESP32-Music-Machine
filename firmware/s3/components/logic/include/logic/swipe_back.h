// iPhone-style "swipe right to go back": the page follows the finger sideways and goes back if dragged far enough
// or flicked. Plain C, host-tested (tests/host/test_swipe_back.c). The UI feeds it the touch point every poll.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWIPE_BACK_SLOP      12    // px of movement before the direction is decided
#define SWIPE_BACK_DISTANCE  120   // px: released past this, it goes back (a third of the 360 px screen)
#define SWIPE_BACK_FLICK_MIN 40    // px: a flick also goes back once the page has moved this far
#define SWIPE_BACK_FLICK_V   500   // px/s rightwards at release for a flick

typedef enum {
    SWIPE_BACK_IDLE,       // nothing for us (not touched, or this touch is a tap / vertical scroll)
    SWIPE_BACK_STARTED,    // this touch just became a sideways drag: stop it acting as a tap or scroll
    SWIPE_BACK_DRAGGING,   // still dragging: show the page at swipe_back_offset
    SWIPE_BACK_GO,         // released: go back
    SWIPE_BACK_CANCEL,     // released: not far enough, put the page back
} swipe_back_event_t;

typedef struct {
    bool down;         // touch held
    bool decided;      // direction decided for this touch
    bool tracking;     // ... and it is a rightward drag
    int16_t x0, y0;    // where the touch started
    int16_t x_last;
    uint32_t t_last;
    int32_t offset;    // px the page is moved right (>= 0)
    int32_t v;         // px/s, smoothed
} swipe_back_t;

void swipe_back_init(swipe_back_t *s);
// One touch sample: pressed or not, the point (ignored when not pressed), the time.
swipe_back_event_t swipe_back_update(swipe_back_t *s, bool pressed, int16_t x, int16_t y, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
