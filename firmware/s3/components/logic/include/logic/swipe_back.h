// "Swipe to go back": the page follows the finger and goes back if dragged far enough or flicked. Back is the way
// the page came from: right for the Audio output page (it slides in from the right), up for the tune list and the
// library picker (they come down from the top), down for Settings (it comes up from below). Plain C, host-tested
// (tests/host/test_swipe_back.c). The UI feeds it the touch point every poll.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWIPE_BACK_SLOP      12    // px of movement before the direction is decided
#define SWIPE_BACK_DISTANCE  120   // px: released past this, it goes back (a third of the 360 px screen)
#define SWIPE_BACK_FLICK_MIN 40    // px: a flick also goes back once the page has moved this far
#define SWIPE_BACK_FLICK_V   500   // px/s in the back direction at release for a flick

typedef enum { SWIPE_BACK_RIGHT, SWIPE_BACK_UP, SWIPE_BACK_DOWN } swipe_back_dir_t;

typedef enum {
    SWIPE_BACK_IDLE,       // nothing for us (not touched, or this touch is a tap / vertical scroll)
    SWIPE_BACK_STARTED,    // this touch just became a drag in the back direction: stop it acting as a tap or scroll
    SWIPE_BACK_DRAGGING,   // still dragging: show the page at swipe_back_offset
    SWIPE_BACK_GO,         // released: go back
    SWIPE_BACK_CANCEL,     // released: not far enough, put the page back
} swipe_back_event_t;

typedef struct {
    swipe_back_dir_t dir;
    bool down;         // touch held
    bool decided;      // direction decided for this touch
    bool tracking;     // ... and it is a drag in the back direction
    bool blocked;      // the UI says this touch can't go back (e.g. Settings' rows aren't scrolled to the top)
    int16_t f0, c0;    // where the touch started: along the back direction, and across it
    int16_t f_last;
    uint32_t t_last;
    int32_t offset;    // px the page is moved in the back direction (>= 0)
    int32_t v;         // px/s in the back direction, smoothed
} swipe_back_t;

void swipe_back_init(swipe_back_t *s);                              // back = right
void swipe_back_init_dir(swipe_back_t *s, swipe_back_dir_t dir);
// One touch sample: pressed or not, the point (ignored when not pressed), the time.
swipe_back_event_t swipe_back_update(swipe_back_t *s, bool pressed, int16_t x, int16_t y, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
