#include "logic/screen.h"

screen_state_t screen_state(uint32_t idle_ms, bool playing, bool on_usb)
{
    if (!on_usb && idle_ms >= (playing ? SCREEN_OFF_PLAYING_MS : SCREEN_OFF_PAUSED_MS)) {
        return SCREEN_OFF;
    }
    return idle_ms >= SCREEN_DIM_MS ? SCREEN_DIM : SCREEN_ON;
}

uint8_t screen_duty(screen_state_t s, uint8_t full_duty)
{
    if (s == SCREEN_OFF) {
        return 0;
    }
    if (s == SCREEN_DIM) {
        uint32_t d = (uint32_t)full_duty * SCREEN_DIM_PERCENT / 100u;
        return (uint8_t)(d < 8u ? (full_duty < 8u ? full_duty : 8u) : d);
    }
    return full_duty;
}

const char *screen_state_name(screen_state_t s)
{
    return s == SCREEN_OFF ? "dark" : s == SCREEN_DIM ? "dimmed" : "on";
}
