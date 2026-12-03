// What the player plays (plain C, no ESP-IDF headers; host-tested: tests/host/test_program.c): one tune, or a set
// of two tunes (markers/sets.txt) treated as one longer "virtual" tune.
//
// A program is a list of segments, each a stretch of one tune's file, played one after the other. Positions in the
// program ("program samples") count from the start of the first segment. Sections are the program's speeds, the
// same idea as a tune's plays (logic/playback.h speed_t):
//   - one tune: one segment, the whole file; section i = play i (from its marker; the lead-in before the first
//     marker belongs to section 0). Same numbers as speed_at/speed_start, so a single tune plays exactly as before.
//   - a set of A then B: section j = A's play j, then B's play j. A play runs from its marker to the next marker (or
//     the end of the file). The set starts at A's first marker (no lead-ins). If the tunes have different numbers of
//     plays, the set has as many sections as the shorter one: first with first, last with last, and the longer tune's
//     extra middle plays are left out (with one shared play, the first of each).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "logic/playback.h"
#include "logic/tune_index.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PROGRAM_MAX_SECTIONS TUNE_INDEX_MAX_MARKERS
#define PROGRAM_MAX_SEGS     (2 * PROGRAM_MAX_SECTIONS)

typedef struct {
    uint8_t part;      // 0 = the chosen tune (A), 1 = its partner (B)
    uint32_t start;    // in that tune's samples
    uint32_t end;      // exclusive
    uint32_t at;       // where it starts in the program
} program_seg_t;

typedef struct {
    bool is_set;
    uint8_t seg_count;
    program_seg_t seg[PROGRAM_MAX_SEGS];
    uint8_t section_count;                              // >= 1
    uint32_t section_start[PROGRAM_MAX_SECTIONS + 1];   // where each section's stretch begins; [count] = total
                                                        // (one tune: [0] = 0, so the lead-in is in section 0)
    uint32_t play_start[PROGRAM_MAX_SECTIONS];          // where "play this speed" starts (a tune's marker)
    uint32_t handover[PROGRAM_MAX_SECTIONS];            // set: where B takes over inside section j (0 for one tune)
    uint8_t a_play[PROGRAM_MAX_SECTIONS];               // which play of A / of B section j uses (0-based)
    uint8_t b_play[PROGRAM_MAX_SECTIONS];
    uint8_t a_plays, b_plays;                           // how many plays each tune has (b_plays 0 for one tune)
    uint32_t total;                                     // program length in samples
} program_t;

// One tune as a program.
void program_single(program_t *p, const tune_info_t *t);
// The set "a then b". False (and *p is a's single program) if their sample rates differ.
bool program_set(program_t *p, const tune_info_t *a, const tune_info_t *b);
// True if the set dropped plays because the tunes have different numbers (worth a warning).
bool program_trimmed(const program_t *p);

// Which segment plays program sample pos (clamped to the last sample), and the sample in that tune's file.
uint8_t program_locate(const program_t *p, uint32_t pos, uint32_t *tune_sample);
// Program sample where segment s ends (exclusive).
uint32_t program_seg_end(const program_t *p, uint8_t s);

// The section at pos, as a speed_t: index, count, start = its play start, end = where the next section begins.
// For one tune this equals speed_at() on the tune.
void program_section_at(const program_t *p, uint32_t pos, speed_t *out);
// Where "play section i" starts (i clamped to the last section).
uint32_t program_play_start(const program_t *p, uint8_t i);

// A saved position (ms) back to a program sample: at or past the end gives the first section's play start.
uint32_t program_resume_sample(const program_t *p, uint32_t position_ms, uint32_t sample_rate);

#ifdef __cplusplus
}
#endif
