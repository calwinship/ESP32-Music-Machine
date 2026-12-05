// The player: one task that reads tunes by path under BSP_TUNES_PATH, decodes MP3 and feeds I2S.
// Other tasks talk to it only through the functions below (a command queue), so it owns all player state.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "logic/playback.h"

// In a set of two (markers/sets.txt) the player plays the chosen tune's play 1, its partner's play 1, then both
// play 2s and so on, as one longer "program" (logic/program.h). Times and speeds below are then the set's.
typedef struct {
    char title[TUNE_INDEX_MAX_TITLE + 1];   // UTF-8 (or an error message); in a set, the tune being heard
    char artist[TUNE_INDEX_MAX_ARTIST + 1]; // UTF-8, "" if none; of the tune being heard
    uint32_t tune_id;                       // the chosen tune (in a set: the one that plays first)
    uint16_t icon;                          // FontAwesome code point (tools/icons.txt) of the tune being heard
    uint32_t colour;                        // its theme colour 0xRRGGBB
    char image[TUNE_INDEX_MAX_NAME + 1];    // its picture (8.3 name under BSP_TUNES_PATH), "" = show the icon
    uint16_t heard;                         // index of the tune being heard (in a set: A or B)
    uint32_t elapsed_ms;                    // position in the recording (in a set: in the set)
    uint32_t total_ms;
    player_state_t state;
    uint16_t tune;                          // the chosen tune, 0-based, in index order (libraries, then titles)
    uint16_t tune_count;                    // in the whole index
    uint8_t library;                        // the chosen tune's library (0-based) ...
    uint8_t library_count;
    uint32_t library_id;                    // ... its ID (0 before INDEX.BIN v5) ...
    uint16_t lib_first, lib_count;          // ... and its tunes
    bool set;                               // playing the chosen tune as a set with its partner
    uint16_t partner;                       // set: the partner's index
    uint8_t speed;                          // current play (0-based) and how many the tune (or set) has
    uint8_t speed_count;
    uint16_t speed_permille;                // progress through the current play
    uint32_t speed_bounds_ms[TUNE_INDEX_MAX_MARKERS + 1];   // speed i: [i]..[i+1]; [0] = 0, [speed_count] = end
    uint32_t handover_ms[TUNE_INDEX_MAX_MARKERS];           // set: where the partner takes over in speed i
} player_status_t;

// resume: start paused at this tune/position (as its set if resume_set and it still has its partner) if the tune
// still exists (in that library if it is still there, else the first tune with that ID); otherwise play the first
// tune at the start speed.
void player_task_start(bool resume, uint32_t resume_library_id, uint32_t resume_tune_id, uint32_t resume_ms,
                       bool resume_set);
// All safe from any task (e.g. LVGL callbacks). Commands are dropped if the queue is full.
void player_task_tap(void);                     // play/pause; after the end: restart at the start speed
void player_task_restart_speed(void);           // play the current speed from its start
void player_task_play_speed(uint8_t index);     // play this speed (0 = slowest) from its start
void player_task_seek(int32_t clicks);          // +/- SEEK_STEP_MS per click (logic/controls.h)
void player_task_select_tune(uint16_t tune, bool set);   // play this tune (set: then its partner) at the start speed
// The speed every chosen tune starts at (logic/prefs.h speed_pref_t); takes effect from the next tune chosen.
void player_task_set_start_speed(uint8_t pref);
// Auto-play (logic/prefs.h autoplay_mode_t): when it is not Off, the end of the speed playing starts the next tune
// (list order or shuffled) at the start speed, or the same speed again, after a 300 ms pause. Takes effect at once.
void player_task_set_autoplay(uint8_t mode);
void player_status_get(player_status_t *out);   // consistent snapshot
// Tune list for the UI (valid once tune_count in the status is > 0; the index never changes after that).
typedef struct {
    char title[TUNE_INDEX_MAX_TITLE + 1];   // UTF-8
    char artist[TUNE_INDEX_MAX_ARTIST + 1]; // UTF-8, "" if none
    uint32_t colour;                        // 0xRRGGBB
    uint16_t icon;                          // FontAwesome code point
    uint32_t total_ms;
    uint8_t speed_count;
    int16_t partner;                        // its partner's index in a set of two (same library), or -1
    char image[TUNE_INDEX_MAX_NAME + 1];    // 8.3 name of its picture under BSP_TUNES_PATH, "" if none
} player_tune_brief_t;
bool player_tune_brief(uint16_t tune, player_tune_brief_t *out);
// Library li of the index (valid once tune_count > 0): its name, ID and tunes. False if li is out of range.
bool player_library(uint8_t li, tune_library_t *out);
