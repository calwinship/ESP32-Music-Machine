// Host tests for logic/screen (dim / dark timing, backlight duty).
#include <stdio.h>

#include "logic/screen.h"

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

int main(void)
{
    CHECK_EQ(screen_state(0, true, false), SCREEN_ON);
    CHECK_EQ(screen_state(19999, true, false), SCREEN_ON);
    CHECK_EQ(screen_state(20000, true, false), SCREEN_DIM);
    CHECK_EQ(screen_state(60000, true, false), SCREEN_OFF);      // playing: dark after a minute
    CHECK_EQ(screen_state(60000, false, false), SCREEN_DIM);     // paused: still dimmed ...
    CHECK_EQ(screen_state(120000, false, false), SCREEN_OFF);    // ... dark after two
    CHECK_EQ(screen_state(600000, true, true), SCREEN_DIM);      // on USB: never dark
    CHECK_EQ(screen_duty(SCREEN_ON, 255), 255);
    CHECK_EQ(screen_duty(SCREEN_DIM, 255), 63);
    CHECK_EQ(screen_duty(SCREEN_DIM, 64), 16);                   // 25 % brightness, dimmed
    CHECK_EQ(screen_duty(SCREEN_DIM, 20), 8);                    // floor: stays visible
    CHECK_EQ(screen_duty(SCREEN_DIM, 5), 5);                     // never brighter than chosen
    CHECK_EQ(screen_duty(SCREEN_OFF, 255), 0);
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
