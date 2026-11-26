// Host tests for logic/chip_link (S3 <-> ESP32-U4WDH UART link: echo test pattern).
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "logic/chip_link.h"
#include "logic/link.h"

static int g_checks, g_failures;
#define CHECK(cond)                                                              \
    do {                                                                         \
        g_checks++;                                                              \
        if (!(cond)) {                                                           \
            g_failures++;                                                        \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
        }                                                                        \
    } while (0)
#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        long long _a = (long long)(a), _b = (long long)(b);                      \
        g_checks++;                                                              \
        if (_a != _b) {                                                          \
            g_failures++;                                                        \
            printf("FAIL %s:%d: %s == %lld, expected %lld\n", __FILE__, __LINE__, \
                   #a, _a, _b);                                                  \
        }                                                                        \
    } while (0)

static void test_roundtrip(void)
{
    uint8_t p[CHIP_LINK_MAX_PAYLOAD];
    for (uint32_t seq = 0; seq < 300; seq++) {
        chip_link_pattern(seq, p, sizeof p);
        uint32_t got = 0xFFFFFFFFu;
        CHECK(chip_link_pattern_ok(p, sizeof p, &got));
        CHECK_EQ(got, seq);
    }
    chip_link_pattern(7, p, 4);   // seq only
    uint32_t got;
    CHECK(chip_link_pattern_ok(p, 4, &got));
    CHECK_EQ(got, 7);
    CHECK(!chip_link_pattern_ok(p, 3, &got));   // too short
}

static void test_detects_damage(void)
{
    uint8_t p[CHIP_LINK_MAX_PAYLOAD];
    uint32_t got;
    chip_link_pattern(42, p, sizeof p);
    for (size_t i = 4; i < sizeof p; i += 97) {   // any single flipped bit in the data
        p[i] ^= 0x10;
        CHECK(!chip_link_pattern_ok(p, sizeof p, &got));
        p[i] ^= 0x10;
    }
    p[0] ^= 1;   // a damaged seq no longer matches its data
    CHECK(!chip_link_pattern_ok(p, sizeof p, &got));
}

static void test_varied_bytes(void)
{
    // Every byte value appears (so frame magic 'K' inside the payload is exercised) and frames differ by seq.
    uint8_t a[CHIP_LINK_MAX_PAYLOAD], b[CHIP_LINK_MAX_PAYLOAD];
    int seen[256] = {0};
    for (uint32_t seq = 0; seq < 8; seq++) {
        chip_link_pattern(seq, a, sizeof a);
        for (size_t i = 4; i < sizeof a; i++) seen[a[i]] = 1;
    }
    int values = 0;
    for (int v = 0; v < 256; v++) values += seen[v];
    CHECK_EQ(values, 256);
    chip_link_pattern(1, a, sizeof a);
    chip_link_pattern(2, b, sizeof b);
    CHECK(memcmp(a + 4, b + 4, sizeof a - 4) != 0);
}

static void test_fits_link_frame(void)
{
    // An echo frame of the largest payload encodes and decodes through logic/link unchanged.
    static uint8_t frame[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD], rxbuf[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD];
    uint8_t p[CHIP_LINK_MAX_PAYLOAD];
    chip_link_pattern(9, p, sizeof p);
    size_t n = link_encode('E', p, sizeof p, frame, sizeof frame);
    CHECK_EQ(n, sizeof frame);
    link_rx_t rx;
    link_rx_init(&rx, rxbuf, sizeof rxbuf);
    link_frame_t f;
    size_t used = 0;
    CHECK(link_rx_feed(&rx, frame, n, &used, &f));
    CHECK_EQ(used, n);
    CHECK_EQ(f.type, 'E');
    uint32_t seq;
    CHECK(chip_link_pattern_ok(f.payload, f.len, &seq));
    CHECK_EQ(seq, 9);
}

int main(void)
{
    test_roundtrip();
    test_detects_damage();
    test_varied_bytes();
    test_fits_link_frame();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
