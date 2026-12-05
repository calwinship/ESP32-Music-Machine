// Settings kept in NVS (namespace "player"): volume, where to resume, and the one-byte settings (SETTING_* keys).
// NVS is never touched by ./sync-tunes. (An old "guide_seen" key may still be there: unused since 2026-12-05.)
#pragma once
#include <stdbool.h>
#include <stdint.h>

void settings_init(void);                                   // nvs_flash_init (erases only an unusable partition)
int32_t settings_volume(void);                              // VOLUME_DEFAULT if unset or invalid
void settings_save_volume(int32_t volume);
// Where to resume: the tune, the position, whether it was playing as its set of two (then the position is in the
// set), and its library (INDEX.BIN v5 ID; 0 = not known). False if never saved.
bool settings_resume(uint32_t *tune_id, uint32_t *position_ms, bool *set, uint32_t *library_id);
void settings_save_resume(uint32_t tune_id, uint32_t position_ms, bool set, uint32_t library_id);
// One-byte settings (NVS keys are at most 15 characters). settings_u8 returns `fallback` if unset.
#define SETTING_DEF_SPEED "def_speed"   // speed a chosen tune starts at: logic/prefs.h speed_pref_t
#define SETTING_KNOB_MODE "knob_mode"   // 0 = turn seeks, hold = volume; 1 = turn sets volume, hold = seek
#define SETTING_BRIGHT    "bright"      // backlight level 0..BRIGHT_LEVELS-1, logic/prefs.h
#define SETTING_AUTOPLAY  "autoplay"    // logic/prefs.h autoplay_mode_t
uint8_t settings_u8(const char *key, uint8_t fallback);
void settings_save_u8(const char *key, uint8_t value);
