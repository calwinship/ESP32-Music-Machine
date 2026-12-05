// Host tests for logic/prefs (start speed, brightness, auto-play, storage used).
#include <stdio.h>

#include "logic/prefs.h"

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

static void test_speed_pref(void)
{
    // 3 speeds (Dad's library, most of the user's tunes)
    CHECK_EQ(speed_pref_section(SPEED_PREF_SLOW, 3), 0);
    CHECK_EQ(speed_pref_section(SPEED_PREF_MEDIUM, 3), 1);
    CHECK_EQ(speed_pref_section(SPEED_PREF_FAST, 3), 2);
    // 2 speeds: Medium means Slow
    CHECK_EQ(speed_pref_section(SPEED_PREF_MEDIUM, 2), 0);
    CHECK_EQ(speed_pref_section(SPEED_PREF_FAST, 2), 1);
    // 1 speed, 0 speeds, 4 and 5 speeds, nonsense
    CHECK_EQ(speed_pref_section(SPEED_PREF_FAST, 1), 0);
    CHECK_EQ(speed_pref_section(SPEED_PREF_FAST, 0), 0);
    CHECK_EQ(speed_pref_section(SPEED_PREF_MEDIUM, 4), 1);
    CHECK_EQ(speed_pref_section(SPEED_PREF_MEDIUM, 5), 2);
    CHECK_EQ(speed_pref_section(99, 3), 0);
    CHECK_EQ(SPEED_PREF_DEFAULT, SPEED_PREF_SLOW);
}

static void test_bright(void)
{
    CHECK_EQ(bright_percent(0), 25);
    CHECK_EQ(bright_percent(3), 100);
    CHECK_EQ(bright_percent(7), 100);
    CHECK_EQ(bright_duty(0), 64);
    CHECK_EQ(bright_duty(1), 128);
    CHECK_EQ(bright_duty(3), 255);
    CHECK_EQ(bright_duty(BRIGHT_DEFAULT), 255);
}

static void test_autoplay(void)
{
    CHECK_EQ(autoplay_cycle(AUTOPLAY_NEXT), AUTOPLAY_SHUFFLE);
    CHECK_EQ(autoplay_cycle(AUTOPLAY_SHUFFLE), AUTOPLAY_REPEAT);
    CHECK_EQ(autoplay_cycle(AUTOPLAY_REPEAT), AUTOPLAY_NEXT);   // three modes: no Off any more
    CHECK_EQ(autoplay_cycle(AUTOPLAY_OFF), AUTOPLAY_NEXT);
    CHECK_EQ(autoplay_cycle(42), AUTOPLAY_NEXT);
    // library of tunes 10..14
    CHECK_EQ(autoplay_next_tune(AUTOPLAY_NEXT, 10, 5, 12, 0), 13);
    CHECK_EQ(autoplay_next_tune(AUTOPLAY_NEXT, 10, 5, 14, 0), 10);   // wraps inside the library
    CHECK_EQ(autoplay_next_tune(AUTOPLAY_REPEAT, 10, 5, 12, 0), 12);
    CHECK_EQ(autoplay_next_tune(AUTOPLAY_OFF, 10, 5, 12, 0), 12);
    CHECK_EQ(autoplay_next_tune(AUTOPLAY_NEXT, 10, 5, 3, 0), 3);     // not in the library: stay
    for (uint32_t r = 0; r < 50; r++) {
        uint16_t t = autoplay_next_tune(AUTOPLAY_SHUFFLE, 10, 5, 12, r * 2654435761u);
        CHECK_EQ(t >= 10 && t <= 14 && t != 12, 1);
    }
    CHECK_EQ(autoplay_next_tune(AUTOPLAY_SHUFFLE, 0, 1, 0, 7), 0);   // one tune: itself
}

static void test_storage(void)
{
    const uint64_t mb = 1024ull * 1024ull;
    CHECK_EQ(storage_usable_bytes(true, 480 * mb), 480 * mb);                       // the user's card
    CHECK_EQ(storage_usable_bytes(true, 32768 * mb), STORAGE_FAT16_MAX_BYTES);      // 32 GB: FAT16 limit
    CHECK_EQ(storage_usable_bytes(false, 13 * mb), 13 * mb);                        // flash partition
    CHECK_EQ(storage_used_percent(180 * mb, 480 * mb), 38);                         // 37.5 rounds up
    CHECK_EQ(storage_used_percent(1, 480 * mb), 1);
    CHECK_EQ(storage_used_percent(0, 480 * mb), 0);
    CHECK_EQ(storage_used_percent(500 * mb, 480 * mb), 100);
    CHECK_EQ(storage_used_percent(5, 0), 0);
}

int main(void)
{
    test_speed_pref();
    test_bright();
    test_autoplay();
    test_storage();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
