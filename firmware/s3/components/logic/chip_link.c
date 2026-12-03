#include "logic/chip_link.h"

#include "logic/link.h"

#include <string.h>

// xorshift32, seeded from seq (never 0)
static uint32_t seed(uint32_t seq)
{
    uint32_t x = seq * 2654435761u ^ 0xA5A5A5A5u;
    return x ? x : 1u;
}

static uint8_t next(uint32_t *x)
{
    *x ^= *x << 13;
    *x ^= *x >> 17;
    *x ^= *x << 5;
    return (uint8_t)(*x >> 24);
}

void chip_link_pattern(uint32_t seq, uint8_t *payload, size_t n)
{
    link_put_u32(payload, seq);
    uint32_t x = seed(seq);
    for (size_t i = 4; i < n; i++) {
        payload[i] = next(&x);
    }
}

bool chip_link_pattern_ok(const uint8_t *payload, size_t n, uint32_t *seq)
{
    if (n < 4) {
        return false;
    }
    *seq = link_get_u32(payload);
    uint32_t x = seed(*seq);
    for (size_t i = 4; i < n; i++) {
        if (payload[i] != next(&x)) {
            return false;
        }
    }
    return true;
}

void chip_link_status_pack(const chip_link_status_t *s, uint8_t out[CHIP_LINK_STATUS_BYTES])
{
    link_put_u32(out, s->read_index);
    link_put_u32(out + 4, s->buffered);
    link_put_u32(out + 8, s->underruns);
    link_put_u32(out + 12, s->lost);
    link_put_u32(out + 16, s->speaker);
    link_put_u32(out + 20, s->flags);
}

bool chip_link_status_unpack(const uint8_t *p, size_t n, chip_link_status_t *s)
{
    if (n < CHIP_LINK_STATUS_BYTES) {
        return false;
    }
    s->read_index = link_get_u32(p);
    s->buffered = link_get_u32(p + 4);
    s->underruns = link_get_u32(p + 8);
    s->lost = link_get_u32(p + 12);
    s->speaker = link_get_u32(p + 16);
    s->flags = link_get_u32(p + 20);
    return true;
}

uint32_t chip_link_audio_room(uint32_t sent, uint32_t read_index, uint32_t target)
{
    int32_t outstanding = (int32_t)(sent - read_index);   // wrap-safe
    if (outstanding < 0) {
        outstanding = 0;
    }
    return (uint32_t)outstanding >= target ? 0 : target - (uint32_t)outstanding;
}

// Longest prefix of s (at most max bytes) that does not end inside a UTF-8 character.
static size_t utf8_cut(const char *s, size_t len, size_t max)
{
    if (len <= max) {
        return len;
    }
    size_t n = max;
    while (n > 0 && ((uint8_t)s[n] & 0xC0) == 0x80) {   // s[n] continues a character that started before it
        n--;
    }
    return n;
}

size_t chip_link_device_pack(const chip_link_device_t *d, uint8_t *out)
{
    memcpy(out, d->addr, 6);
    out[6] = (uint8_t)d->rssi;
    size_t n = utf8_cut(d->name, strnlen(d->name, sizeof d->name), CHIP_LINK_NAME_MAX);
    memcpy(out + 7, d->name, n);
    return 7 + n;
}

uint32_t chip_link_known_use(chip_link_device_t *list, uint32_t n, uint32_t max, const chip_link_device_t *d)
{
    if (max == 0) {
        return 0;
    }
    if (n > max) {
        n = max;
    }
    chip_link_device_t entry = *d;
    uint32_t at = n;   // where d is now (n: not in the list)
    for (uint32_t i = 0; i < n; i++) {
        if (memcmp(list[i].addr, d->addr, 6) == 0) {
            at = i;
            break;
        }
    }
    if (at < n && !entry.name[0]) {
        memcpy(entry.name, list[at].name, sizeof entry.name);
    }
    if (at == n) {
        at = n < max ? n++ : n - 1;   // new: the last slot (dropping the oldest if full)
    }
    memmove(&list[1], &list[0], at * sizeof *list);
    list[0] = entry;
    return n;
}

size_t chip_link_known_pack(const chip_link_device_t *list, uint32_t n, uint8_t *out)
{
    if (n > CHIP_LINK_KNOWN_MAX) {
        n = CHIP_LINK_KNOWN_MAX;
    }
    size_t len = 1;
    out[0] = (uint8_t)n;
    for (uint32_t i = 0; i < n; i++) {
        size_t k = chip_link_device_pack(&list[i], out + len + 1);
        out[len] = (uint8_t)k;
        len += 1 + k;
    }
    return len;
}

uint32_t chip_link_known_unpack(const uint8_t *p, size_t n, chip_link_device_t *list, uint32_t max)
{
    if (n < 1) {
        return 0;
    }
    uint32_t count = p[0], got = 0;
    size_t off = 1;
    while (got < count && got < max && off < n) {
        size_t k = p[off];
        if (k > n - off - 1 || !chip_link_device_unpack(p + off + 1, k, &list[got])) {
            break;
        }
        off += 1 + k;
        got++;
    }
    return got;
}

bool chip_link_device_unpack(const uint8_t *p, size_t n, chip_link_device_t *d)
{
    if (n < 7) {
        return false;
    }
    memcpy(d->addr, p, 6);
    d->rssi = (int8_t)p[6];
    size_t len = utf8_cut((const char *)p + 7, n - 7, CHIP_LINK_NAME_MAX);
    memcpy(d->name, p + 7, len);
    d->name[len] = '\0';
    for (size_t i = 0; i < len; i++) {   // a stray NUL would hide the rest; show it as a space
        if (d->name[i] == '\0') {
            d->name[i] = ' ';
        }
    }
    return true;
}
