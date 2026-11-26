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
