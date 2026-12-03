// Endless (wrapping) list of full-screen pages (plain C, no ESP-IDF headers; host-tested: tests/host/test_list_wrap.c).
//
// The list has n pages, one page tall each. The scrolling column holds n + 2 pages:
//     column page 0      = a copy of page n-1
//     column page 1 .. n = pages 0 .. n-1
//     column page n + 1  = a copy of page 0
// The copies look exactly like their twins, so the column can jump between a copy and its twin without anything
// visibly changing. That is how the list goes round forever in a column of fixed length.
//
// The knob moves an unwrapped "position" (pixels, any value: row r is at r * page). wrap_column_y turns it into a
// scroll offset in the column; the copy at the end makes the step from page n-1 to page 0 look continuous.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// i modulo n, always in 0..n-1 (also for negative i). n must be > 0.
int32_t wrap_index(int32_t i, int32_t n);

// Scroll offset in the column that shows unwrapped position `pos`: always in [page, (n + 1) * page).
int32_t wrap_column_y(int32_t pos, int32_t n, int32_t page);

// Where the column should rest instead of `y`: a resting position inside a copy moves to the same place on its twin
// (y < page: + n pages; y > n * page: - n pages). Anything else comes back unchanged.
int32_t wrap_twin_y(int32_t y, int32_t n, int32_t page);

// The list page (0..n-1) that is mostly on screen at column offset y.
int32_t wrap_row_at(int32_t y, int32_t n, int32_t page);

// Unwrapped position (0 .. n * page - 1) of column offset y; feed it back to wrap_column_y to get the same view.
int32_t wrap_pos_of(int32_t y, int32_t n, int32_t page);

#ifdef __cplusplus
}
#endif
