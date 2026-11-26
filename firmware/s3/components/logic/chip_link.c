#include "logic/chip_link.h"

#include "logic/link.h"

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
