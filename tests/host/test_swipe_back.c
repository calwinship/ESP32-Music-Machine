// Host tests for logic/swipe_back (swipe right to go back).
#include <stdio.h>

#include "logic/swipe_back.h"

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

// Drags from (x, y) by (dx, dy) in `steps` 20 ms samples; returns the event of the last sample. *t advances.
static swipe_back_event_t drag(swipe_back_t *s, int x, int y, int dx, int dy, int steps, uint32_t *t)
{
    swipe_back_event_t ev = swipe_back_update(s, true, (int16_t)x, (int16_t)y, *t);
    for (int i = 1; i <= steps; i++) {
        *t += 20;
        ev = swipe_back_update(s, true, (int16_t)(x + dx * i / steps), (int16_t)(y + dy * i / steps), *t);
    }
    return ev;
}

static void test_tap_is_ignored(void)
{
    swipe_back_t s;
    swipe_back_init(&s);
    uint32_t t = 0;
    CHECK_EQ(drag(&s, 100, 100, 5, -4, 5, &t), SWIPE_BACK_IDLE);   // within the slop
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_IDLE);
}

static void test_slow_drag_far_goes_back(void)
{
    swipe_back_t s;
    swipe_back_init(&s);
    uint32_t t = 0;
    swipe_back_update(&s, true, 60, 180, t);
    t += 20;
    CHECK_EQ(swipe_back_update(&s, true, 75, 182, t), SWIPE_BACK_STARTED);
    CHECK_EQ(s.offset, 15);
    CHECK_EQ(drag(&s, 75, 182, 100, 6, 50, &t), SWIPE_BACK_DRAGGING);   // slow: 2 px per sample
    CHECK_EQ(s.offset, 115);
    t += 20;
    swipe_back_update(&s, true, 190, 188, t);   // 130 px
    t += 200;
    swipe_back_update(&s, true, 190, 188, t);   // held still: no flick
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_GO);
}

static void test_short_slow_drag_cancels(void)
{
    swipe_back_t s;
    swipe_back_init(&s);
    uint32_t t = 0;
    drag(&s, 100, 100, 80, 0, 40, &t);   // 80 px, 2 px per sample (100 px/s)
    CHECK_EQ(s.offset, 80);
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_CANCEL);
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 40), SWIPE_BACK_IDLE);   // once only
}

static void test_flick_goes_back(void)
{
    swipe_back_t s;
    swipe_back_init(&s);
    uint32_t t = 0;
    drag(&s, 100, 100, 60, 0, 3, &t);   // 60 px in 60 ms: 1000 px/s
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_GO);
    swipe_back_init(&s);
    drag(&s, 100, 100, 30, 0, 2, &t);   // fast but only 30 px: not enough
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_CANCEL);
}

static void test_vertical_and_left_ignored(void)
{
    swipe_back_t s;
    swipe_back_init(&s);
    uint32_t t = 0;
    CHECK_EQ(drag(&s, 180, 200, 10, -120, 10, &t), SWIPE_BACK_IDLE);   // scrolling a list
    CHECK_EQ(drag(&s, 190, 80, 100, 0, 10, &t), SWIPE_BACK_IDLE);      // same touch turning sideways: still a scroll
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t), SWIPE_BACK_IDLE);
    CHECK_EQ(drag(&s, 200, 180, -150, 0, 10, &t), SWIPE_BACK_IDLE);    // leftwards
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t), SWIPE_BACK_IDLE);
    CHECK_EQ(drag(&s, 100, 100, 20, 30, 2, &t), SWIPE_BACK_IDLE);      // more down than right
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t), SWIPE_BACK_IDLE);
}

static void test_drag_back_left_clamps(void)
{
    swipe_back_t s;
    swipe_back_init(&s);
    uint32_t t = 0;
    drag(&s, 100, 100, 50, 0, 10, &t);
    CHECK_EQ(drag(&s, 150, 100, -90, 0, 10, &t), SWIPE_BACK_DRAGGING);   // back past the start
    CHECK_EQ(s.offset, 0);
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_CANCEL);
}

static void test_up_and_down(void)
{
    swipe_back_t s;
    uint32_t t = 0;
    swipe_back_init_dir(&s, SWIPE_BACK_UP);   // tune list: it came down from the top, so back is up
    CHECK_EQ(drag(&s, 180, 250, 5, -150, 10, &t), SWIPE_BACK_DRAGGING);
    CHECK_EQ(s.offset, 150);
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_GO);
    CHECK_EQ(drag(&s, 100, 180, 150, 0, 10, &t), SWIPE_BACK_IDLE);      // sideways: the pages scroll
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_IDLE);
    CHECK_EQ(drag(&s, 180, 100, 0, 150, 10, &t), SWIPE_BACK_IDLE);      // down: not back
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_IDLE);

    swipe_back_init_dir(&s, SWIPE_BACK_DOWN);   // Settings: it came up from below, so back is down
    CHECK_EQ(drag(&s, 180, 100, 0, 60, 3, &t), SWIPE_BACK_DRAGGING);     // a flick
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_GO);
    CHECK_EQ(s.dir, SWIPE_BACK_DOWN);                                    // kept for the next touch

    swipe_back_update(&s, true, 180, 100, t += 20);   // rows not at the top: the UI blocks this touch
    s.blocked = true;
    CHECK_EQ(drag(&s, 180, 100, 0, 200, 10, &t), SWIPE_BACK_IDLE);
    CHECK_EQ(swipe_back_update(&s, false, 0, 0, t + 20), SWIPE_BACK_IDLE);
    CHECK_EQ(s.blocked, 0);                                              // only that touch
}

int main(void)
{
    test_tap_is_ignored();
    test_slow_drag_far_goes_back();
    test_short_slow_drag_cancels();
    test_flick_goes_back();
    test_vertical_and_left_ignored();
    test_drag_back_left_clamps();
    test_up_and_down();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
