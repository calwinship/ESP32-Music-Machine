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

static void test_status_roundtrip(void)
{
    chip_link_status_t a = {.read_index = 0xDEADBEEF, .buffered = 13230, .underruns = 3, .lost = 510,
                            .speaker = CHIP_LINK_SPEAKER_STREAMING}, b;
    uint8_t p[CHIP_LINK_STATUS_BYTES];
    chip_link_status_pack(&a, p);
    CHECK(chip_link_status_unpack(p, sizeof p, &b));
    CHECK_EQ(b.read_index, a.read_index);
    CHECK_EQ(b.buffered, a.buffered);
    CHECK_EQ(b.underruns, a.underruns);
    CHECK_EQ(b.lost, a.lost);
    CHECK_EQ(b.speaker, a.speaker);
    CHECK(!chip_link_status_unpack(p, sizeof p - 1, &b));
}

static void test_audio_room(void)
{
    const uint32_t T = CHIP_LINK_AUDIO_TARGET;
    CHECK_EQ(chip_link_audio_room(0, 0, T), T);
    CHECK_EQ(chip_link_audio_room(1000, 0, T), T - 1000);
    CHECK_EQ(chip_link_audio_room(T, 0, T), 0);
    CHECK_EQ(chip_link_audio_room(T + 5, 0, T), 0);                 // over target (stale status): nothing
    CHECK_EQ(chip_link_audio_room(100, 200, T), T);                 // ESP32 ahead of us (cannot happen): full room
    CHECK_EQ(chip_link_audio_room(5, 0xFFFFFFF0u, T), T - 21);      // across the 2^32 wrap
    // Budget check: capacity holds the target plus a status interval of the fastest refill, with margin.
    CHECK(CHIP_LINK_AUDIO_TARGET + CHIP_LINK_AUDIO_RATE * CHIP_LINK_STATUS_MS / 1000 < CHIP_LINK_AUDIO_CAPACITY);
    CHECK(CHIP_LINK_AUDIO_PREBUFFER < CHIP_LINK_AUDIO_TARGET);
    CHECK_EQ(4 + 2 * CHIP_LINK_AUDIO_MAX_SAMPLES <= CHIP_LINK_MAX_PAYLOAD, 1);
}

static void test_device_roundtrip(void)
{
    chip_link_device_t a = {.addr = {0x25, 0xb9, 0x77, 0x82, 0x20, 0x6c}, .rssi = -61}, b;
    strcpy(a.name, "J33");
    uint8_t p[7 + CHIP_LINK_NAME_MAX];
    size_t n = chip_link_device_pack(&a, p);
    CHECK_EQ(n, 10);
    CHECK(chip_link_device_unpack(p, n, &b));
    CHECK(memcmp(b.addr, a.addr, 6) == 0);
    CHECK_EQ(b.rssi, -61);
    CHECK(strcmp(b.name, "J33") == 0);
    CHECK(!chip_link_device_unpack(p, 6, &b));
    chip_link_device_t empty = {.addr = {1, 2, 3, 4, 5, 6}};   // a device that sent no name
    n = chip_link_device_pack(&empty, p);
    CHECK_EQ(n, 7);
    CHECK(chip_link_device_unpack(p, n, &b));
    CHECK_EQ(b.name[0], 0);
}

static void test_device_long_names(void)
{
    uint8_t p[7 + 64];
    chip_link_device_t d;
    // Received: 50 ASCII bytes -> first 40 kept.
    memset(p, 0, 7);
    memset(p + 7, 'x', 50);
    CHECK(chip_link_device_unpack(p, 57, &d));
    CHECK_EQ(strlen(d.name), CHIP_LINK_NAME_MAX);
    // 39 ASCII bytes then a 2-byte character (o-acute) that would end at byte 41: cut before it, not inside it.
    memset(p + 7, 'a', 39);
    p[7 + 39] = 0xC3;
    p[7 + 40] = 0xB3;
    CHECK(chip_link_device_unpack(p, 7 + 41, &d));
    CHECK_EQ(strlen(d.name), 39);
    // The same at exactly 40 bytes fits whole.
    memset(p + 7, 'a', 38);
    p[7 + 38] = 0xC3;
    p[7 + 39] = 0xB3;
    CHECK(chip_link_device_unpack(p, 7 + 40, &d));
    CHECK_EQ(strlen(d.name), 40);
    CHECK_EQ((uint8_t)d.name[39], 0xB3);
    // A NUL inside the received name does not hide the rest.
    memcpy(p + 7, "Ab\0cd", 5);
    CHECK(chip_link_device_unpack(p, 12, &d));
    CHECK(strcmp(d.name, "Ab cd") == 0);
}

static void test_status_flags(void)
{
    chip_link_status_t a = {.flags = CHIP_LINK_FLAG_ON | CHIP_LINK_FLAG_SCANNING}, b;
    uint8_t p[CHIP_LINK_STATUS_BYTES];
    chip_link_status_pack(&a, p);
    CHECK(chip_link_status_unpack(p, sizeof p, &b));
    CHECK_EQ(b.flags, CHIP_LINK_FLAG_ON | CHIP_LINK_FLAG_SCANNING);
}

static chip_link_device_t dev(uint8_t id, const char *name)
{
    chip_link_device_t d = {.addr = {0xAA, 0, 0, 0, 0, id}};
    strcpy(d.name, name);
    return d;
}

static void test_known_use(void)
{
    chip_link_device_t list[CHIP_LINK_KNOWN_MAX];
    uint32_t n = 0;
    chip_link_device_t a = dev(1, "J33"), b = dev(2, "Headphones"), c = dev(3, "C"), d = dev(4, "D"), e = dev(5, "E");
    n = chip_link_known_use(list, n, CHIP_LINK_KNOWN_MAX, &a);
    CHECK_EQ(n, 1);
    n = chip_link_known_use(list, n, CHIP_LINK_KNOWN_MAX, &b);   // newest first
    CHECK_EQ(n, 2);
    CHECK(strcmp(list[0].name, "Headphones") == 0 && strcmp(list[1].name, "J33") == 0);
    n = chip_link_known_use(list, n, CHIP_LINK_KNOWN_MAX, &a);   // back to J33: moved up, not added twice
    CHECK_EQ(n, 2);
    CHECK(strcmp(list[0].name, "J33") == 0 && strcmp(list[1].name, "Headphones") == 0);
    n = chip_link_known_use(list, n, CHIP_LINK_KNOWN_MAX, &c);
    n = chip_link_known_use(list, n, CHIP_LINK_KNOWN_MAX, &d);
    CHECK_EQ(n, 4);
    n = chip_link_known_use(list, n, CHIP_LINK_KNOWN_MAX, &e);   // full: the oldest (Headphones) drops off
    CHECK_EQ(n, 4);
    CHECK(strcmp(list[0].name, "E") == 0 && strcmp(list[1].name, "D") == 0 && strcmp(list[2].name, "C") == 0 &&
          strcmp(list[3].name, "J33") == 0);
    n = chip_link_known_use(list, n, CHIP_LINK_KNOWN_MAX, &a);   // the last one moves to the front
    CHECK(strcmp(list[0].name, "J33") == 0 && strcmp(list[3].name, "C") == 0);
    CHECK_EQ(n, 4);
    chip_link_device_t unnamed = dev(3, "");                     // chosen again without a name: keeps "C"
    n = chip_link_known_use(list, n, CHIP_LINK_KNOWN_MAX, &unnamed);
    CHECK(strcmp(list[0].name, "C") == 0 && strcmp(list[1].name, "J33") == 0);
    chip_link_device_t renamed = dev(3, "C2");                   // a new name replaces the old
    chip_link_known_use(list, n, CHIP_LINK_KNOWN_MAX, &renamed);
    CHECK(strcmp(list[0].name, "C2") == 0);
    CHECK_EQ(chip_link_known_use(list, 0, 0, &a), 0);
}

static void test_known_pack(void)
{
    chip_link_device_t list[CHIP_LINK_KNOWN_MAX] = {dev(1, "J33"), dev(2, ""), dev(3, "Headphones")}, got[8];
    uint8_t p[CHIP_LINK_KNOWN_BYTES];
    size_t n = chip_link_known_pack(list, 3, p);
    CHECK_EQ(n, 1 + (1 + 10) + (1 + 7) + (1 + 17));
    CHECK_EQ(chip_link_known_unpack(p, n, got, 8), 3);
    CHECK(strcmp(got[0].name, "J33") == 0 && got[1].name[0] == 0 && strcmp(got[2].name, "Headphones") == 0);
    CHECK_EQ(got[2].addr[5], 3);
    CHECK_EQ(chip_link_known_unpack(p, n, got, 2), 2);       // room for 2
    CHECK_EQ(chip_link_known_unpack(p, n - 1, got, 8), 2);   // cut short: the whole ones only
    CHECK_EQ(chip_link_known_unpack(p, 0, got, 8), 0);
    CHECK_EQ(chip_link_known_pack(list, 0, p), 1);
    CHECK_EQ(chip_link_known_unpack(p, 1, got, 8), 0);
    // Full list with the longest names fits the stated size and one link frame.
    chip_link_device_t big[CHIP_LINK_KNOWN_MAX];
    for (int i = 0; i < CHIP_LINK_KNOWN_MAX; i++) {
        big[i] = dev((uint8_t)i, "");
        memset(big[i].name, 'n', CHIP_LINK_NAME_MAX);
        big[i].name[CHIP_LINK_NAME_MAX] = 0;
    }
    n = chip_link_known_pack(big, CHIP_LINK_KNOWN_MAX, p);
    CHECK_EQ(n, CHIP_LINK_KNOWN_BYTES);
    CHECK(CHIP_LINK_KNOWN_BYTES <= CHIP_LINK_MAX_PAYLOAD);
    CHECK_EQ(chip_link_known_unpack(p, n, got, 8), CHIP_LINK_KNOWN_MAX);
    CHECK_EQ(strlen(got[3].name), CHIP_LINK_NAME_MAX);
    p[1] = 200;   // a length past the end: nothing read past it
    CHECK_EQ(chip_link_known_unpack(p, n, got, 8), 0);
}

int main(void)
{
    test_roundtrip();
    test_detects_damage();
    test_varied_bytes();
    test_fits_link_frame();
    test_status_roundtrip();
    test_audio_room();
    test_device_roundtrip();
    test_device_long_names();
    test_status_flags();
    test_known_use();
    test_known_pack();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
