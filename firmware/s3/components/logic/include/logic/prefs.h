// Settings-page choices and what they mean (plain C, no ESP-IDF headers; host-tested: tests/host/test_prefs.c):
// start speed, knob mode, brightness, auto-play, and storage used. The values are kept in NVS by main/settings.c.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- start speed: every tune chosen (list, auto-play, shuffle) starts at this speed's start ---------------------
typedef enum { SPEED_PREF_SLOW, SPEED_PREF_MEDIUM, SPEED_PREF_FAST, SPEED_PREF_COUNT } speed_pref_t;
#define SPEED_PREF_DEFAULT SPEED_PREF_SLOW   // user, 2026-12-05

// Which of a tune's `count` speeds (ring segments, slowest first) the preference means: Slow = the first, Fast = the
// last, Medium = the middle one ((count - 1) / 2), so a 2-speed tune's Medium is its Slow. Out of range = Slow.
uint8_t speed_pref_section(uint8_t pref, uint8_t count);
const char *speed_pref_name(uint8_t pref);   // "Slow", "Medium", "Fast"

// ---- knob ------------------------------------------------------------------------------------------------------
typedef enum {
    KNOB_TURN_SEEKS,    // turn = +/-2 s; hold the screen = volume for 3 s (as since 2026-11-15)
    KNOB_TURN_VOLUME,   // turn = volume; hold the screen = seek for 3 s
    KNOB_MODE_COUNT
} knob_mode_t;

// ---- brightness ----------------------------------------------------------------------------------------------
#define BRIGHT_LEVELS  4   // 25, 50, 75, 100 %
#define BRIGHT_DEFAULT 3   // 100 %: as before the setting existed
uint8_t bright_percent(uint8_t level);   // out of range = 100
uint8_t bright_duty(uint8_t level);      // backlight PWM duty 0..255

// ---- auto-play: what happens when the speed playing ends (a button on the home screen) ---------------------------
typedef enum {
    AUTOPLAY_OFF,       // carry on through the tune's other speeds, stop at its end. No longer offered (user,
                        // 2026-12-05: "not that useful"); an old saved Off becomes Next
    AUTOPLAY_NEXT,      // the next tune in list order (wrapping), at the start speed
    AUTOPLAY_SHUFFLE,   // a random other tune, at the start speed
    AUTOPLAY_REPEAT,    // the same speed again
    AUTOPLAY_COUNT
} autoplay_mode_t;

#define AUTOPLAY_DEFAULT AUTOPLAY_NEXT
autoplay_mode_t autoplay_cycle(uint8_t mode);   // Next -> Shuffle -> Repeat -> Next (Off or nonsense -> Next)
const char *autoplay_name(uint8_t mode);        // "Off", "Next", "Shuffle", "Repeat"
// The tune to play after `current` among tunes first..first+count-1 (one library), r any random number.
// Repeat (and Off) give `current`.
uint16_t autoplay_next_tune(uint8_t mode, uint16_t first, uint16_t count, uint16_t current, uint32_t r);

// ---- storage used ----------------------------------------------------------------------------------------------
// ./sync-tunes writes one FAT16 volume: at most 65000 clusters of 32 KB (tools/sync_tunes.py FAT16_MAX_CLUSTERS),
// so only that much of a bigger card can hold tunes.
#define STORAGE_FAT16_MAX_BYTES (65000ull * 32768ull)
// What tunes can use: the SD card up to the FAT16 limit; the flash partition as it is.
uint64_t storage_usable_bytes(bool sd, uint64_t card_or_partition_bytes);
// Percent of usable taken by used, rounded up (any use shows at least 1), at most 100; 0 if usable is 0.
uint8_t storage_used_percent(uint64_t used, uint64_t usable);

#ifdef __cplusplus
}
#endif
