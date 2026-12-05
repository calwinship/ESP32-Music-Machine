// INDEX.BIN parser (plain C, no ESP-IDF headers; host-tested against tests/host/fixtures/index_v*.bin).
// The format is written by tools/sync_tunes.py (write_index): little-endian, CRC32 at the end. tune_index_open()
// checks every byte the getters will read, so a corrupt or truncated file is rejected up front.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TUNE_INDEX_VERSION     5   // v2 added icon + colour, v3 the partner (sets of two), v4 the artist,
                                   // v5 libraries and an image per tune; v2 to v4 are still read (one library)
#define TUNE_INDEX_MAX_MARKERS 8
#define TUNE_INDEX_MAX_TITLE   100   // bytes of UTF-8
#define TUNE_INDEX_MAX_ARTIST  64    // bytes of UTF-8
#define TUNE_INDEX_MAX_NAME    12    // 8.3 file name
#define TUNE_INDEX_MAX_LIBRARIES 16
#define TUNE_INDEX_MAX_LIBNAME 40    // bytes of UTF-8

typedef enum {
    TUNE_INDEX_OK = 0,
    TUNE_INDEX_ERR_SIZE,     // too short, or length field doesn't match
    TUNE_INDEX_ERR_CRC,
    TUNE_INDEX_ERR_HEADER,   // magic, version or codec
    TUNE_INDEX_ERR_RECORD,   // a tune record is inconsistent or runs past the end
} tune_index_err_t;

typedef struct {
    const uint8_t *data;     // caller keeps the buffer alive
    size_t len;
    uint16_t count;
    uint16_t version;        // 2 to 5
    uint8_t library_count;   // >= 1 (before v5: one library holding every tune)
    size_t records;          // where the first tune record starts
} tune_index_t;

// A library: a group of tunes shown on its own in the tune list (v5; markers/<library>/ on the Mac).
typedef struct {
    uint32_t id;             // FNV-1a of its normalised name (0 before v5); remembered to resume
    uint16_t first, count;   // its tunes: first..first+count-1
    char name[TUNE_INDEX_MAX_LIBNAME + 1];   // "" before v5
} tune_library_t;

typedef struct {
    uint32_t tune_id;            // stable: FNV-1a of the normalised title (play history key)
    uint32_t sample_rate;
    uint32_t total_samples;      // playable samples (tune timeline)
    uint32_t file_bytes;
    uint16_t delay;              // decoded samples before tune sample 0
    uint16_t samples_per_frame;
    uint16_t seconds_count;      // = ceil(total_samples / sample_rate)
    uint8_t channels;
    uint8_t marker_count;
    uint16_t icon;               // FontAwesome codepoint (U+E000..U+F8FF), drawn with the icon font
    uint32_t colour;             // tune theme colour, 0x00RRGGBB
    uint32_t partner_id;         // tune ID of its partner in a set of two (markers/sets.txt); 0 = none
    char file_name[TUNE_INDEX_MAX_NAME + 1];
    char title[TUNE_INDEX_MAX_TITLE + 1];
    char artist[TUNE_INDEX_MAX_ARTIST + 1];   // "" if none (and in v2/v3 files)
    char image[TUNE_INDEX_MAX_NAME + 1];      // 8.3 name of its picture on the card, "" if none (and before v5)
    uint32_t markers_ms[TUNE_INDEX_MAX_MARKERS];  // start of each play, increasing
    const uint8_t *seconds;      // seconds_count x {u32 byte offset, u32 frame}; read with tune_second()
} tune_info_t;

uint32_t tune_crc32(const uint8_t *p, size_t n);   // IEEE 802.3 (same as Python's zlib.crc32)

tune_index_err_t tune_index_open(tune_index_t *ix, const uint8_t *data, size_t len);
const char *tune_index_err_str(tune_index_err_t e);

// Tune i (0-based, in title order). Returns false if i >= count.
bool tune_index_get(const tune_index_t *ix, uint16_t i, tune_info_t *out);
// The tune with this ID: true and *i = its position, or false if there is none (also for id 0). With several
// libraries the same title (ID) can be in more than one: this finds the first; tune_index_find_in looks in one.
bool tune_index_find(const tune_index_t *ix, uint32_t tune_id, uint16_t *i);
bool tune_index_find_in(const tune_index_t *ix, uint32_t tune_id, uint16_t first, uint16_t count, uint16_t *i);

// Library li (0-based). False if li >= library_count.
bool tune_index_library(const tune_index_t *ix, uint8_t li, tune_library_t *out);
// The library holding tune i (0 if i is out of range).
uint8_t tune_index_library_of(const tune_index_t *ix, uint16_t i);
// The library with this ID: true and *li, or false (also for id 0).
bool tune_index_find_library(const tune_index_t *ix, uint32_t id, uint8_t *li);

// Where decoding must start for any target sample inside second s (s < seconds_count).
void tune_second(const tune_info_t *t, uint32_t s, uint32_t *byte_offset, uint32_t *start_frame);

#ifdef __cplusplus
}
#endif
