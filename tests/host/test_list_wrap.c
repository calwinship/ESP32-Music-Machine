// Host tests for logic/list_wrap (the endless tune list).
#include <stdio.h>
#include <stdlib.h>

#include "logic/list_wrap.h"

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
#define CHECK(c) CHECK_EQ(!!(c), 1)

#define PAGE 360

static void test_wrap_index(void)
{
    CHECK_EQ(wrap_index(0, 5), 0);
    CHECK_EQ(wrap_index(4, 5), 4);
    CHECK_EQ(wrap_index(5, 5), 0);
    CHECK_EQ(wrap_index(-1, 5), 4);
    CHECK_EQ(wrap_index(-5, 5), 0);
    CHECK_EQ(wrap_index(-6, 5), 4);
    CHECK_EQ(wrap_index(123, 1), 0);
    CHECK_EQ(wrap_index(-7, 1), 0);
}

// What the screen shows at column offset y, as "list page at the top edge" + pixels into it. Copies show their twin.
static void view(int32_t y, int32_t n, int32_t *page, int32_t *px)
{
    int32_t col = y / PAGE;
    *px = y % PAGE;
    *page = col == 0 ? n - 1 : col == n + 1 ? 0 : col - 1;
}

// The knob spins 3+ laps each way, one click at a time and in fast bursts: the view moves by exactly the step every
// time (no jump at the wrap), the offset never leaves the column, and each stop shows the right page.
static void test_laps(int32_t n)
{
    int32_t pos = 0, row = 0;
    const int32_t steps[] = {1, 1, 3, 1, 2, 7, 1, -1, -1, -4, -1, -2, -9, -1, 5, -5};
    for (int dir = -1; dir <= 1; dir += 2) {
        for (int lap = 0; lap < 4 * n + 3; lap++) {
            for (size_t k = 0; k < sizeof(steps) / sizeof(steps[0]); k++) {
                int32_t clicks = dir * abs(steps[k]);
                int32_t target = pos + clicks * PAGE;
                // Animate in 7 px steps (like frames): every frame moves the view by exactly 7 px.
                while (pos != target) {
                    int32_t step = target > pos ? (target - pos < 7 ? target - pos : 7)
                                                : (pos - target < 7 ? pos - target : 7);
                    int32_t next = target > pos ? pos + step : pos - step;
                    int32_t y0 = wrap_column_y(pos, n, PAGE), y1 = wrap_column_y(next, n, PAGE);
                    CHECK(y1 >= PAGE && y1 < (n + 1) * PAGE);
                    int32_t p0, x0, p1, x1;
                    view(y0, n, &p0, &x0);
                    view(y1, n, &p1, &x1);
                    // Same picture moved by `step`: the top edge advanced step px through the (wrapped) pages.
                    // (measured round one lap of n pages, so a step back reads as "a lap minus step")
                    int32_t moved = wrap_index((p1 - p0) * PAGE + x1 - x0, n * PAGE);
                    CHECK_EQ(moved, next > pos ? step : n * PAGE - step);
                    pos = next;
                }
                row += clicks;
                int32_t y = wrap_column_y(pos, n, PAGE);
                CHECK_EQ(wrap_row_at(y, n, PAGE), wrap_index(row, n));
                CHECK_EQ(y % PAGE, 0);   // at rest on a whole page
                CHECK_EQ(wrap_twin_y(y, n, PAGE), y);   // and never left resting in a copy
            }
        }
    }
}

// Touch flicks can come to rest on a copy: it must move to its twin, showing the same page.
static void test_twins(void)
{
    const int32_t n = 5;
    CHECK_EQ(wrap_twin_y(0, n, PAGE), 5 * PAGE);            // copy of page 4 at the top -> page 4
    CHECK_EQ(wrap_twin_y(6 * PAGE, n, PAGE), PAGE);         // copy of page 0 at the bottom -> page 0
    CHECK_EQ(wrap_twin_y(PAGE, n, PAGE), PAGE);             // real pages stay
    CHECK_EQ(wrap_twin_y(5 * PAGE, n, PAGE), 5 * PAGE);
    CHECK_EQ(wrap_twin_y(3 * PAGE, n, PAGE), 3 * PAGE);
    for (int32_t y = 0; y <= 6 * PAGE; y += 30) {           // the twin always shows the same page
        CHECK_EQ(wrap_row_at(wrap_twin_y(y, n, PAGE), n, PAGE), wrap_row_at(y, n, PAGE));
    }
    CHECK_EQ(wrap_row_at(0, n, PAGE), 4);
    CHECK_EQ(wrap_row_at(6 * PAGE, n, PAGE), 0);
    CHECK_EQ(wrap_row_at(PAGE + PAGE / 2 - 1, n, PAGE), 0);   // under half way: still page 0
    CHECK_EQ(wrap_row_at(PAGE + PAGE / 2, n, PAGE), 1);
    CHECK_EQ(wrap_pos_of(wrap_column_y(-PAGE, n, PAGE), n, PAGE), 4 * PAGE);
    CHECK_EQ(wrap_column_y(wrap_pos_of(0, n, PAGE), n, PAGE), 5 * PAGE);   // resync from a copy lands on its twin
}

int main(void)
{
    test_wrap_index();
    const int32_t sizes[] = {1, 2, 3, 4, 7, 28};   // 28 = 25 tunes + the 3 menu pages
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        test_laps(sizes[i]);
    }
    test_twins();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
