#include "logic/tune_index.h"

#include <string.h>

#define HEADER_LEN    16
#define RECORD_LEN_V2 36
#define RECORD_LEN_V3 40   // + u32 partner_id
#define RECORD_LEN_V4 44   // + u8 artist_len, 3 zero bytes
#define RECORD_LEN_V5 44   // as v4, but the byte after artist_len is image_len (then 2 zero bytes)
#define LIB_HEAD_LEN  4    // v5, after the header: u8 library count, 3 zero bytes
#define LIB_LEN       12   // v5, each library: u32 id, u16 first, u16 count, u8 name_len, 3 zero bytes; then the name
#define CODEC_MP3     1

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint32_t tune_crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

const char *tune_index_err_str(tune_index_err_t e)
{
    switch (e) {
    case TUNE_INDEX_OK: return "ok";
    case TUNE_INDEX_ERR_SIZE: return "bad size";
    case TUNE_INDEX_ERR_CRC: return "bad CRC";
    case TUNE_INDEX_ERR_HEADER: return "bad header (magic/version/codec)";
    case TUNE_INDEX_ERR_RECORD: return "bad tune record";
    }
    return "?";
}

// Parse and fully validate the record at data[pos], which must end by `end`. On success fills *t and *next.
static bool parse_record(uint16_t version, const uint8_t *data, size_t pos, size_t end, tune_info_t *t,
                         size_t *next)
{
    const uint32_t RECORD_LEN = version >= 4   ? RECORD_LEN_V4
                                : version >= 3 ? RECORD_LEN_V3
                                               : RECORD_LEN_V2;   // fixed part of the record
    if (pos > end || end - pos < RECORD_LEN) {
        return false;
    }
    const uint8_t *r = data + pos;
    uint32_t rec_len = rd32(r);
    memset(t, 0, sizeof(*t));
    t->tune_id = rd32(r + 4);
    t->sample_rate = rd32(r + 8);
    t->total_samples = rd32(r + 12);
    t->file_bytes = rd32(r + 16);
    t->delay = (uint16_t)rd16(r + 20);
    t->samples_per_frame = (uint16_t)rd16(r + 22);
    t->seconds_count = (uint16_t)rd16(r + 24);
    t->channels = r[26];
    t->marker_count = r[27];
    uint32_t name_len = r[28], title_len = r[29];
    t->icon = (uint16_t)rd16(r + 30);
    t->colour = rd32(r + 32);
    t->partner_id = version >= 3 ? rd32(r + 36) : 0;
    uint32_t artist_len = version >= 4 ? r[40] : 0;
    uint32_t image_len = version >= 5 ? r[41] : 0;

    if (rec_len < RECORD_LEN || rec_len > end - pos) {
        return false;
    }
    uint64_t expect = (uint64_t)RECORD_LEN + name_len + title_len + artist_len + image_len + 4u * t->marker_count +
                      8u * t->seconds_count;
    if (expect != rec_len) {
        return false;
    }
    if (t->tune_id == 0 || t->sample_rate < 8000 || t->sample_rate > 192000 || t->samples_per_frame == 0 ||
        t->channels < 1 || t->channels > 2 || t->total_samples == 0 || t->file_bytes == 0 ||
        t->marker_count > TUNE_INDEX_MAX_MARKERS || name_len < 1 || name_len > TUNE_INDEX_MAX_NAME ||
        title_len < 1 || title_len > TUNE_INDEX_MAX_TITLE || artist_len > TUNE_INDEX_MAX_ARTIST ||
        image_len > TUNE_INDEX_MAX_NAME ||
        t->icon < 0xE000 || t->icon > 0xF8FF || t->colour > 0xFFFFFFu || t->partner_id == t->tune_id) {
        return false;
    }
    if (t->seconds_count != (t->total_samples + (uint64_t)t->sample_rate - 1) / t->sample_rate) {
        return false;
    }

    const uint8_t *p = r + RECORD_LEN;
    for (uint32_t i = 0; i < name_len; i++) {
        if (p[i] < 0x21 || p[i] > 0x7E || p[i] == '/') {
            return false;
        }
    }
    memcpy(t->file_name, p, name_len);
    p += name_len;
    for (uint32_t i = 0; i < title_len; i++) {
        if (p[i] == 0) {
            return false;
        }
    }
    memcpy(t->title, p, title_len);
    p += title_len;
    for (uint32_t i = 0; i < artist_len; i++) {
        if (p[i] == 0) {
            return false;
        }
    }
    memcpy(t->artist, p, artist_len);
    p += artist_len;
    for (uint32_t i = 0; i < image_len; i++) {
        if (p[i] < 0x21 || p[i] > 0x7E || p[i] == '/') {
            return false;
        }
    }
    memcpy(t->image, p, image_len);
    p += image_len;

    uint64_t duration_ms = (uint64_t)t->total_samples * 1000u / t->sample_rate;
    for (uint32_t i = 0; i < t->marker_count; i++) {
        t->markers_ms[i] = rd32(p + 4 * i);
        if (t->markers_ms[i] >= duration_ms || (i && t->markers_ms[i] <= t->markers_ms[i - 1])) {
            return false;
        }
    }
    p += 4u * t->marker_count;

    t->seconds = p;
    uint32_t prev_off = 0, prev_frame = 0;
    for (uint32_t s = 0; s < t->seconds_count; s++) {
        uint32_t off = rd32(p + 8 * s), frame = rd32(p + 8 * s + 4);
        // The start frame must come no later than the first frame of that second, and both must be monotonic.
        uint64_t first_frame = ((uint64_t)s * t->sample_rate + t->delay) / t->samples_per_frame;
        if (off >= t->file_bytes || frame > first_frame || off < prev_off || frame < prev_frame) {
            return false;
        }
        prev_off = off;
        prev_frame = frame;
    }
    *next = pos + rec_len;
    return true;
}

tune_index_err_t tune_index_open(tune_index_t *ix, const uint8_t *data, size_t len)
{
    memset(ix, 0, sizeof(*ix));
    if (!data || len < HEADER_LEN + 4) {
        return TUNE_INDEX_ERR_SIZE;
    }
    if (tune_crc32(data, len - 4) != rd32(data + len - 4)) {
        return TUNE_INDEX_ERR_CRC;
    }
    uint16_t version = (uint16_t)rd16(data + 4);
    if (memcmp(data, "TIDX", 4) != 0 || version < 2 || version > TUNE_INDEX_VERSION || data[8] != CODEC_MP3) {
        return TUNE_INDEX_ERR_HEADER;
    }
    if (rd32(data + 12) != len) {
        return TUNE_INDEX_ERR_SIZE;
    }
    uint16_t count = (uint16_t)rd16(data + 6);
    size_t pos = HEADER_LEN, end = len - 4;
    uint8_t libs = 1;
    if (version >= 5) {   // library table: in order, each at least one tune, together every tune; names and IDs set
        if (end - pos < LIB_HEAD_LEN) {
            return TUNE_INDEX_ERR_SIZE;
        }
        libs = data[pos];
        pos += LIB_HEAD_LEN;
        if (libs < 1 || libs > TUNE_INDEX_MAX_LIBRARIES) {
            return TUNE_INDEX_ERR_HEADER;
        }
        uint32_t at = 0;
        for (uint8_t li = 0; li < libs; li++) {
            if (end - pos < LIB_LEN) {
                return TUNE_INDEX_ERR_SIZE;
            }
            const uint8_t *l = data + pos;
            uint32_t name_len = l[8];
            if (rd32(l) == 0 || rd16(l + 4) != at || rd16(l + 6) == 0 || name_len < 1 ||
                name_len > TUNE_INDEX_MAX_LIBNAME || end - pos - LIB_LEN < name_len ||
                memchr(l + LIB_LEN, 0, name_len)) {
                return TUNE_INDEX_ERR_HEADER;
            }
            at += rd16(l + 6);
            pos += LIB_LEN + name_len;
        }
        if (at != count) {
            return TUNE_INDEX_ERR_HEADER;
        }
    }
    size_t records = pos;
    for (uint16_t i = 0; i < count; i++) {
        tune_info_t t;
        if (!parse_record(version, data, pos, end, &t, &pos)) {
            return TUNE_INDEX_ERR_RECORD;
        }
    }
    if (pos != end) {
        return TUNE_INDEX_ERR_RECORD;
    }
    ix->data = data;
    ix->len = len;
    ix->count = count;
    ix->version = version;
    ix->library_count = libs;
    ix->records = records;
    return TUNE_INDEX_OK;
}

bool tune_index_get(const tune_index_t *ix, uint16_t i, tune_info_t *out)
{
    if (!ix->data || i >= ix->count) {
        return false;
    }
    size_t pos = ix->records, end = ix->len - 4;
    for (uint16_t k = 0; k <= i; k++) {
        if (!parse_record(ix->version, ix->data, pos, end, out, &pos)) {
            return false;  // cannot happen after a successful tune_index_open
        }
    }
    return true;
}

bool tune_index_find_in(const tune_index_t *ix, uint32_t tune_id, uint16_t first, uint16_t count, uint16_t *i)
{
    tune_info_t t;
    for (uint32_t k = first; tune_id && k < (uint32_t)first + count && k < ix->count; k++) {
        if (tune_index_get(ix, (uint16_t)k, &t) && t.tune_id == tune_id) {
            *i = (uint16_t)k;
            return true;
        }
    }
    return false;
}

bool tune_index_find(const tune_index_t *ix, uint32_t tune_id, uint16_t *i)
{
    return tune_index_find_in(ix, tune_id, 0, ix->count, i);
}

bool tune_index_library(const tune_index_t *ix, uint8_t li, tune_library_t *out)
{
    if (!ix->data || li >= ix->library_count) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (ix->version < 5) {
        out->count = ix->count;
        return true;
    }
    size_t pos = HEADER_LEN + LIB_HEAD_LEN;
    for (uint8_t k = 0;; k++) {   // checked by tune_index_open
        const uint8_t *l = ix->data + pos;
        if (k == li) {
            out->id = rd32(l);
            out->first = (uint16_t)rd16(l + 4);
            out->count = (uint16_t)rd16(l + 6);
            memcpy(out->name, l + LIB_LEN, l[8]);
            return true;
        }
        pos += LIB_LEN + l[8];
    }
}

uint8_t tune_index_library_of(const tune_index_t *ix, uint16_t i)
{
    tune_library_t lib;
    for (uint8_t li = 0; tune_index_library(ix, li, &lib); li++) {
        if (i >= lib.first && i - lib.first < lib.count) {
            return li;
        }
    }
    return 0;
}

bool tune_index_find_library(const tune_index_t *ix, uint32_t id, uint8_t *li)
{
    tune_library_t lib;
    for (uint8_t k = 0; id && tune_index_library(ix, k, &lib); k++) {
        if (lib.id == id) {
            *li = k;
            return true;
        }
    }
    return false;
}

void tune_second(const tune_info_t *t, uint32_t s, uint32_t *byte_offset, uint32_t *start_frame)
{
    if (s >= t->seconds_count) {
        s = t->seconds_count - 1u;
    }
    *byte_offset = rd32(t->seconds + 8u * s);
    *start_frame = rd32(t->seconds + 8u * s + 4u);
}
