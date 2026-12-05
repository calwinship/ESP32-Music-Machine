// Host tests for logic/touch_gesture (tap, long press, swipes; decided on release).
#include <stdio.h>

#include "logic/touch_gesture.h"

static int g_checks, g_failures;
#define CHECK_EQ(a, b)                                                                                    \
    do {                                                                                                  \
        long long _a = (long long)(a), _b = (long long)(b);                                               \
        g_checks++;                                                                                       \
        if (_a != _b) {                                                                                   \
            g_failures++;                                                                                 \
            printf("FAIL %s:%d: %s == %lld, expected %lld\n", __FILE__, __LINE__, #a, _a, _b);           \
        }                                                                                                 \
    } while (0)

// A touch from (x, y) moving by (dx, dy) evenly over `steps` 20 ms samples, then released 20 ms later.
// Counts the events seen while held; returns the release event.
typedef struct {
    int press, drag, longs;
} seen_t;

static tg_event_t touch(int x, int y, int dx, int dy, int steps, seen_t *seen)
{
    touch_gesture_t g;
    touch_gesture_init(&g);
    seen_t s = {0};
    uint32_t t = 1000;
    for (int i = 0; i <= steps; i++, t += 20) {
        int px = x + (steps ? dx * i / steps : 0), py = y + (steps ? dy * i / steps : 0);
        tg_event_t e = touch_gesture_update(&g, true, (int16_t)px, (int16_t)py, t);
        s.press += e == TG_PRESS;
        s.drag += e == TG_DRAG;
        s.longs += e == TG_LONG;
    }
    if (seen) {
        *seen = s;
    }
    return touch_gesture_update(&g, false, 0, 0, t);
}

static void test_tap(void)
{
    seen_t s;
    CHECK_EQ(touch(180, 180, 0, 0, 5, &s), TG_TAP);   // 100 ms, still
    CHECK_EQ(s.press, 1);
    CHECK_EQ(s.drag, 0);
    CHECK_EQ(touch(180, 180, 8, -7, 5, NULL), TG_TAP);   // wobble inside the slop
}

static void test_long_press(void)
{
    seen_t s;
    CHECK_EQ(touch(180, 180, 0, 0, 30, &s), TG_CANCEL);   // 600 ms held: long press sent while held, not a tap
    CHECK_EQ(s.longs, 1);
    touch_gesture_t g;   // held still 500 ms (long press), then dragged 100 px: still that long press, no swipe
    touch_gesture_init(&g);
    uint32_t t = 0;
    int longs = 0, drags = 0;
    for (int i = 0; i <= 25; i++, t += 20) {
        longs += touch_gesture_update(&g, true, 180, 180, t) == TG_LONG;
    }
    for (int i = 1; i <= 10; i++, t += 20) {
        drags += touch_gesture_update(&g, true, (int16_t)(180 + 10 * i), 180, t) == TG_DRAG;
    }
    CHECK_EQ(longs, 1);
    CHECK_EQ(drags, 0);
    CHECK_EQ(touch_gesture_update(&g, false, 0, 0, t), TG_CANCEL);
}

static void test_slow_swipe_is_never_a_tap_or_long_press(void)
{
    seen_t s;
    // 80 px down over 2 s (40 px/s): far below LVGL's 150 px/s gesture speed, which made this a tap before.
    CHECK_EQ(touch(180, 100, 0, 80, 100, &s), TG_SWIPE_DOWN);
    CHECK_EQ(s.drag, 1);
    CHECK_EQ(s.longs, 0);   // it moved past the slop (12 px) at 300 ms, before the long-press time
}

static void test_directions(void)
{
    CHECK_EQ(touch(180, 60, 5, 120, 10, NULL), TG_SWIPE_DOWN);   // pull-down from the top edge (ring band)
    CHECK_EQ(touch(180, 300, -10, -100, 10, NULL), TG_SWIPE_UP);
    CHECK_EQ(touch(100, 180, 120, 30, 10, NULL), TG_SWIPE_RIGHT);
    CHECK_EQ(touch(260, 180, -120, -30, 10, NULL), TG_SWIPE_LEFT);
}

static void test_flick_and_short(void)
{
    CHECK_EQ(touch(180, 150, 0, 40, 4, NULL), TG_SWIPE_DOWN);   // 40 px in 80 ms: a quick flick
    CHECK_EQ(touch(180, 150, 0, 40, 40, NULL), TG_CANCEL);      // 40 px in 800 ms: too short and slow
    CHECK_EQ(touch(180, 150, 0, 20, 2, NULL), TG_CANCEL);       // 20 px: under the flick distance
}

static void test_drag_back_cancels(void)
{
    touch_gesture_t g;
    touch_gesture_init(&g);
    uint32_t t = 0;
    touch_gesture_update(&g, true, 180, 100, t);
    for (int i = 1; i <= 10; i++) {
        touch_gesture_update(&g, true, 180, (int16_t)(100 + 8 * i), t += 20);   // 80 px down
    }
    for (int i = 1; i <= 10; i++) {
        touch_gesture_update(&g, true, 180, (int16_t)(180 - 7 * i), t += 20);   // and most of the way back
    }
    CHECK_EQ(touch_gesture_update(&g, false, 0, 0, t + 20), TG_CANCEL);
}

static void test_axis_fixed_at_slop(void)
{
    touch_gesture_t g;
    touch_gesture_init(&g);
    uint32_t t = 0;
    touch_gesture_update(&g, true, 180, 180, t);
    CHECK_EQ(touch_gesture_update(&g, true, 195, 184, t += 20), TG_DRAG);   // horizontal at the slop
    CHECK_EQ(g.vertical, 0);
    touch_gesture_update(&g, true, 200, 260, t += 20);                     // then mostly down
    CHECK_EQ(touch_gesture_update(&g, false, 0, 0, t + 20), TG_CANCEL);   // only 20 px along its axis
}

static void test_release_without_press(void)
{
    touch_gesture_t g;
    touch_gesture_init(&g);
    CHECK_EQ(touch_gesture_update(&g, false, 0, 0, 5), TG_NONE);
}

int main(void)
{
    test_tap();
    test_long_press();
    test_slow_swipe_is_never_a_tap_or_long_press();
    test_directions();
    test_flick_and_short();
    test_drag_back_cancels();
    test_axis_fixed_at_slop();
    test_release_without_press();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
