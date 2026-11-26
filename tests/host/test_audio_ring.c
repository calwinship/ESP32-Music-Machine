// Host tests for logic/audio_ring (ESP32 buffer between the S3's audio frames and the Bluetooth sender).
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "logic/audio_ring.h"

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

#define CAP 1000
#define PRE 100

static int16_t g_buf[CAP];
static int16_t g_out[2 * 4096];

static void ramp(int16_t *p, uint32_t n, int16_t start)
{
    for (uint32_t i = 0; i < n; i++) p[i] = (int16_t)(start + (int16_t)i);
}

static void test_prebuffer_then_stereo(void)
{
    audio_ring_t r;
    audio_ring_init(&r, g_buf, CAP, PRE);
    int16_t in[PRE];
    ramp(in, PRE, 1);
    audio_ring_write(&r, 0, in, PRE - 1);         // one short of the prebuffer: silence, not an underrun
    audio_ring_read_stereo(&r, g_out, 10);
    for (int i = 0; i < 20; i++) CHECK_EQ(g_out[i], 0);
    CHECK_EQ(r.underruns, 0);
    CHECK_EQ(audio_ring_read_index(&r), 0);
    audio_ring_write(&r, PRE - 1, in + PRE - 1, 1);
    audio_ring_read_stereo(&r, g_out, 3);         // now plays, same sample on both channels
    CHECK_EQ(g_out[0], 1); CHECK_EQ(g_out[1], 1);
    CHECK_EQ(g_out[2], 2); CHECK_EQ(g_out[3], 2);
    CHECK_EQ(g_out[4], 3); CHECK_EQ(g_out[5], 3);
    CHECK_EQ(audio_ring_read_index(&r), 3);
    CHECK_EQ(r.count, PRE - 3);
}

static void test_underrun_fades_and_counts_once(void)
{
    audio_ring_t r;
    audio_ring_init(&r, g_buf, CAP, PRE);
    int16_t in[PRE];
    for (int i = 0; i < PRE; i++) in[i] = 10000;
    audio_ring_write(&r, 0, in, PRE);
    audio_ring_read_stereo(&r, g_out, PRE + AUDIO_RING_FADE + 50);
    CHECK_EQ(r.underruns, 1);
    CHECK_EQ(g_out[2 * (PRE - 1)], 10000);                 // last real sample
    CHECK(g_out[2 * PRE] < 10000 && g_out[2 * PRE] > 9000); // fade starts just below it
    for (int i = 1; i < AUDIO_RING_FADE; i++) {
        CHECK(g_out[2 * (PRE + i)] <= g_out[2 * (PRE + i - 1)]);   // falls monotonically
    }
    CHECK_EQ(g_out[2 * (PRE + AUDIO_RING_FADE)], 0);       // then silence
    audio_ring_read_stereo(&r, g_out, 500);                 // still empty: no further underruns
    CHECK_EQ(r.underruns, 1);
}

static void test_flush_drops_and_renumbers(void)
{
    audio_ring_t r;
    audio_ring_init(&r, g_buf, CAP, PRE);
    int16_t in[300];
    for (int i = 0; i < 300; i++) in[i] = 5000;
    audio_ring_write(&r, 0, in, 300);
    audio_ring_read_stereo(&r, g_out, 50);
    audio_ring_flush(&r, 300);                     // the S3 has sent 300: next audio is numbered 300
    CHECK_EQ(r.count, 0);
    CHECK_EQ(audio_ring_read_index(&r), 300);
    audio_ring_read_stereo(&r, g_out, AUDIO_RING_FADE + 10);
    CHECK(g_out[0] > 0 && g_out[0] < 5000);        // fade-out, not a click
    CHECK_EQ(g_out[2 * AUDIO_RING_FADE], 0);
    CHECK_EQ(r.underruns, 0);                      // a flush is not an underrun
    int16_t next[PRE];
    for (int i = 0; i < PRE; i++) next[i] = -7;
    audio_ring_write(&r, 300, next, PRE);
    audio_ring_read_stereo(&r, g_out, 1);
    CHECK_EQ(g_out[0], -7);
    CHECK_EQ(r.lost, 0);
    CHECK_EQ(r.dropped, 0);
}

static void test_flush_while_idle_is_silent(void)
{
    audio_ring_t r;
    audio_ring_init(&r, g_buf, CAP, PRE);
    audio_ring_flush(&r, 42);
    audio_ring_read_stereo(&r, g_out, 10);
    for (int i = 0; i < 20; i++) CHECK_EQ(g_out[i], 0);
    CHECK_EQ(audio_ring_read_index(&r), 42);
}

static void test_drain_plays_tail_without_underrun(void)
{
    audio_ring_t r;
    audio_ring_init(&r, g_buf, CAP, PRE);
    int16_t in[30];
    for (int i = 0; i < 30; i++) in[i] = 123;
    audio_ring_write(&r, 0, in, 30);               // less than the prebuffer: a tune's last few samples
    audio_ring_drain(&r);
    audio_ring_read_stereo(&r, g_out, 40);
    CHECK_EQ(g_out[0], 123);
    CHECK_EQ(g_out[2 * 29], 123);
    CHECK_EQ(g_out[2 * 30], 0);                    // no fade: a drain ends cleanly at the tune's own end
    CHECK_EQ(r.underruns, 0);
    CHECK(!r.draining);
    audio_ring_write(&r, 30, in, 10);              // new audio after a drain waits for the prebuffer again
    audio_ring_read_stereo(&r, g_out, 1);
    CHECK_EQ(g_out[0], 0);
}

static void test_lost_frame_keeps_numbering(void)
{
    audio_ring_t r;
    audio_ring_init(&r, g_buf, CAP, PRE);
    int16_t in[200];
    ramp(in, 200, 1);
    audio_ring_write(&r, 0, in, 100);
    audio_ring_write(&r, 150, in + 150, 50);       // 100..149 never arrived
    CHECK_EQ(r.lost, 50);
    CHECK_EQ(r.count, 150);
    CHECK_EQ(audio_ring_read_index(&r), 50);       // as far as the S3 is concerned, 50 are consumed
    audio_ring_read_stereo(&r, g_out, 101);
    CHECK_EQ(g_out[2 * 99], 100);
    CHECK_EQ(g_out[2 * 100], 151);                 // continues with the next frame that arrived
    audio_ring_write(&r, 120, in, 10);             // stale (before end_index 200): dropped
    CHECK_EQ(r.dropped, 10);
    CHECK_EQ(r.count, 49);
}

static void test_full_buffer_drops_but_counts_index(void)
{
    audio_ring_t r;
    audio_ring_init(&r, g_buf, CAP, PRE);
    static int16_t in[CAP + 20];
    ramp(in, CAP + 20, 0);
    audio_ring_write(&r, 0, in, CAP + 20);
    CHECK_EQ(r.count, CAP);
    CHECK_EQ(r.dropped, 20);
    CHECK_EQ(r.end_index, CAP + 20);               // numbering stays in step with the S3
    audio_ring_write(&r, CAP + 20, in, 5);         // so the next frame is not "lost"
    CHECK_EQ(r.lost, 0);
}

static void test_wraps_around_buffer(void)
{
    // 8400 samples through a 1000-sample ring, always 400 ahead of the reader: every sample comes out in order.
    audio_ring_t r;
    audio_ring_init(&r, g_buf, CAP, PRE);
    int16_t in[400];
    uint32_t index = 0;
    ramp(in, 400, 0);
    audio_ring_write(&r, index, in, 400);
    index += 400;
    int16_t expect = 0;
    int in_order = 1;
    for (int round = 0; round < 20; round++) {
        ramp(in, 400, (int16_t)index);
        audio_ring_write(&r, index, in, 400);
        index += 400;
        audio_ring_read_stereo(&r, g_out, 400);
        for (int i = 0; i < 400; i++) {
            in_order &= g_out[2 * i] == expect && g_out[2 * i + 1] == expect;
            expect++;
        }
    }
    CHECK(in_order);
    CHECK_EQ(r.underruns, 0);
    CHECK_EQ(audio_ring_read_index(&r), 8000);
    CHECK_EQ(r.count, 400);
    CHECK_EQ(r.lost, 0);
    CHECK_EQ(r.dropped, 0);
}

static void test_index_wraps_at_2_32(void)
{
    audio_ring_t r;
    audio_ring_init(&r, g_buf, CAP, PRE);
    int16_t in[PRE];
    ramp(in, PRE, 1);
    audio_ring_flush(&r, 0xFFFFFFF0u);
    audio_ring_write(&r, 0xFFFFFFF0u, in, PRE);    // crosses 2^32 (27 h of audio)
    CHECK_EQ(r.lost, 0);
    CHECK_EQ(r.dropped, 0);
    CHECK_EQ(audio_ring_read_index(&r), 0xFFFFFFF0u);
    audio_ring_read_stereo(&r, g_out, 20);
    CHECK_EQ(audio_ring_read_index(&r), 0x4u);
}

int main(void)
{
    test_prebuffer_then_stereo();
    test_underrun_fades_and_counts_once();
    test_flush_drops_and_renumbers();
    test_flush_while_idle_is_silent();
    test_drain_plays_tail_without_underrun();
    test_lost_frame_keeps_numbering();
    test_full_buffer_drops_but_counts_index();
    test_wraps_around_buffer();
    test_index_wraps_at_2_32();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
