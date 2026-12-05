// When the backlight dims and goes dark to save battery (plain C; host-tested: tests/host/test_screen.c).
// The UI tracks the last touch or knob click; any input wakes the screen. While it is dark the first input only wakes
// it (it never plays, pauses or seeks), while dimmed input acts as usual.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCREEN_DIM_MS         20000    // no input this long: dim
#define SCREEN_OFF_PLAYING_MS 60000    // ... and dark, while a tune plays (the music needs no screen)
#define SCREEN_OFF_PAUSED_MS  120000   // ... and dark, while paused or stopped (maybe reading the screen)
#define SCREEN_DIM_PERCENT    25       // dimmed: this much of the chosen brightness

typedef enum { SCREEN_ON, SCREEN_DIM, SCREEN_OFF } screen_state_t;

// on_usb: on USB power the screen dims but never goes dark (no battery to save; handy at the desk).
screen_state_t screen_state(uint32_t idle_ms, bool playing, bool on_usb);
// Backlight duty for a state, given the duty of the chosen brightness. Dimmed is at least 8 so it stays visible.
uint8_t screen_duty(screen_state_t s, uint8_t full_duty);
const char *screen_state_name(screen_state_t s);

#ifdef __cplusplus
}
#endif
