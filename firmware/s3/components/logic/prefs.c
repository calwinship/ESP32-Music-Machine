#include "logic/prefs.h"

#include "logic/controls.h"

uint8_t speed_pref_section(uint8_t pref, uint8_t count)
{
    if (count == 0) {
        return 0;
    }
    switch (pref) {
    case SPEED_PREF_FAST:
        return (uint8_t)(count - 1u);
    case SPEED_PREF_MEDIUM:
        return (uint8_t)((count - 1u) / 2u);
    default:
        return 0;
    }
}

const char *speed_pref_name(uint8_t pref)
{
    return pref == SPEED_PREF_FAST ? "Fast" : pref == SPEED_PREF_MEDIUM ? "Medium" : "Slow";
}

uint8_t bright_percent(uint8_t level)
{
    return level < BRIGHT_LEVELS ? (uint8_t)(25u * (level + 1u)) : 100u;
}

uint8_t bright_duty(uint8_t level)
{
    return (uint8_t)((255u * bright_percent(level) + 50u) / 100u);
}

autoplay_mode_t autoplay_cycle(uint8_t mode)
{
    return mode == AUTOPLAY_NEXT ? AUTOPLAY_SHUFFLE : mode == AUTOPLAY_SHUFFLE ? AUTOPLAY_REPEAT : AUTOPLAY_NEXT;
}

const char *autoplay_name(uint8_t mode)
{
    static const char *const k[] = {"Off", "Next", "Shuffle", "Repeat"};
    return mode < AUTOPLAY_COUNT ? k[mode] : "Off";
}

uint16_t autoplay_next_tune(uint8_t mode, uint16_t first, uint16_t count, uint16_t current, uint32_t r)
{
    if (count == 0 || current < first || current - first >= count) {
        return current;
    }
    uint16_t in = (uint16_t)(current - first);
    switch (mode) {
    case AUTOPLAY_NEXT:
        return (uint16_t)(first + (in + 1u) % count);
    case AUTOPLAY_SHUFFLE:
        return (uint16_t)(first + shuffle_pick(count, in, r));
    default:
        return current;
    }
}

uint64_t storage_usable_bytes(bool sd, uint64_t bytes)
{
    return sd && bytes > STORAGE_FAT16_MAX_BYTES ? STORAGE_FAT16_MAX_BYTES : bytes;
}

uint8_t storage_used_percent(uint64_t used, uint64_t usable)
{
    if (usable == 0) {
        return 0;
    }
    if (used >= usable) {
        return 100;
    }
    return (uint8_t)((used * 100u + usable - 1u) / usable);
}
