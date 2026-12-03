// Host tests for logic/program (one tune, or a set of two, as segments and sections).
#include <stdio.h>
#include <string.h>

#include "logic/program.h"

static int g_checks, g_failures;
#define CHECK_EQ(a, b)                                                                                    \
    do {                                                                                                  \
        long long _a = (long long)(a), _b = (long long)(b);                                               \
        g_checks++;                                                                                       \
        if (_a != _b) {                                                                                   \
            g_failures++;                                                                                 \
            printf("FAIL %s:%d: %s == %lld, expected %lld\n", __FILE__, __LINE__, #a, _a, _b);           \
        }                                                                                                 \
    } while (0)
#define CHECK(c) CHECK_EQ(!!(c), 1)

// At 1000 Hz one sample is one ms, so markers read directly as samples.
static tune_info_t tune(uint32_t id, uint32_t total, int n, const uint32_t *markers)
{
    tune_info_t t;
    memset(&t, 0, sizeof(t));
    t.tune_id = id;
    t.sample_rate = 1000;
    t.total_samples = total;
    t.marker_count = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        t.markers_ms[i] = markers[i];
    }
    return t;
}

// A tune with no partner: the program gives exactly what the existing speed functions give, at every sample.
static void test_single_equals_speed_at(void)
{
    const uint32_t m3[] = {500, 2000, 3500}, m1[] = {700};
    tune_info_t tunes[] = {tune(1, 5000, 3, m3), tune(2, 3000, 1, m1), tune(3, 2000, 0, NULL)};
    for (size_t k = 0; k < 3; k++) {
        const tune_info_t *t = &tunes[k];
        program_t p;
        program_single(&p, t);
        CHECK(!p.is_set);
        CHECK_EQ(p.total, t->total_samples);
        CHECK_EQ(p.seg_count, 1);
        for (uint32_t pos = 0; pos < t->total_samples; pos++) {
            speed_t a, b;
            speed_at(t, pos, &a);
            program_section_at(&p, pos, &b);
            CHECK_EQ(b.index, a.index);
            CHECK_EQ(b.count, a.count);
            CHECK_EQ(b.start, a.start);
            CHECK_EQ(b.end, a.end);
            uint32_t ts;
            CHECK_EQ(program_locate(&p, pos, &ts), 0);
            CHECK_EQ(ts, pos);
        }
        for (uint8_t i = 0; i < 10; i++) {
            CHECK_EQ(program_play_start(&p, i), speed_start(t, i));
        }
        CHECK_EQ(p.section_start[0], 0);   // the ring starts at 0:00 (the lead-in is in section 0)
    }
}

// Same number of plays: section j = A play j then B play j, no gaps, no lead-ins.
static void test_set_three_and_three(void)
{
    const uint32_t ma[] = {500, 2000, 3500}, mb[] = {300, 1300, 2300};
    tune_info_t a = tune(1, 5000, 3, ma), b = tune(2, 3000, 3, mb);
    program_t p;
    CHECK(program_set(&p, &a, &b));
    CHECK(p.is_set);
    CHECK(!program_trimmed(&p));
    CHECK_EQ(p.section_count, 3);
    CHECK_EQ(p.seg_count, 6);
    // A: 500..2000, B: 300..1300 | A: 2000..3500, B: 1300..2300 | A: 3500..5000, B: 2300..3000
    const uint32_t start[] = {500, 300, 2000, 1300, 3500, 2300}, end[] = {2000, 1300, 3500, 2300, 5000, 3000};
    uint32_t at = 0;
    for (uint8_t s = 0; s < 6; s++) {
        CHECK_EQ(p.seg[s].part, s % 2);
        CHECK_EQ(p.seg[s].start, start[s]);
        CHECK_EQ(p.seg[s].end, end[s]);
        CHECK_EQ(p.seg[s].at, at);
        at += end[s] - start[s];
        CHECK_EQ(program_seg_end(&p, s), at);
    }
    CHECK_EQ(p.total, at);
    CHECK_EQ(p.total, 4500 + 2700);
    CHECK_EQ(p.section_start[0], 0);
    CHECK_EQ(p.handover[0], 1500);
    CHECK_EQ(p.section_start[1], 2500);
    CHECK_EQ(p.handover[1], 4000);
    CHECK_EQ(p.section_start[2], 5000);
    CHECK_EQ(p.handover[2], 6500);
    CHECK_EQ(p.section_start[3], 7200);

    // Locate: either side of each boundary, and the clamp at the end.
    uint32_t ts;
    CHECK_EQ(program_locate(&p, 0, &ts), 0);
    CHECK_EQ(ts, 500);
    CHECK_EQ(program_locate(&p, 1499, &ts), 0);
    CHECK_EQ(ts, 1999);
    CHECK_EQ(program_locate(&p, 1500, &ts), 1);   // B takes over
    CHECK_EQ(ts, 300);
    CHECK_EQ(program_locate(&p, 2500, &ts), 2);   // back to A, its second play
    CHECK_EQ(ts, 2000);
    CHECK_EQ(program_locate(&p, 7199, &ts), 5);
    CHECK_EQ(ts, 2999);
    CHECK_EQ(program_locate(&p, 99999, &ts), 5);
    CHECK_EQ(ts, 2999);

    speed_t sp;
    program_section_at(&p, 1600, &sp);   // in B's part of section 0: still section 0
    CHECK_EQ(sp.index, 0);
    CHECK_EQ(sp.count, 3);
    CHECK_EQ(sp.start, 0);
    CHECK_EQ(sp.end, 2500);
    program_section_at(&p, 2500, &sp);
    CHECK_EQ(sp.index, 1);
    CHECK_EQ(program_play_start(&p, 2), 5000);
    CHECK_EQ(program_play_start(&p, 7), 5000);   // clamped
}

// Different numbers of plays: first with first, last with last; the dropped play's time is not in the set.
static void test_set_three_and_two(void)
{
    const uint32_t ma[] = {500, 2000, 3500}, mb[] = {300, 1300};
    tune_info_t a = tune(1, 5000, 3, ma), b = tune(2, 3000, 2, mb);
    program_t p;
    CHECK(program_set(&p, &a, &b));
    CHECK(program_trimmed(&p));
    CHECK_EQ(p.section_count, 2);
    CHECK_EQ(p.a_play[0], 0);
    CHECK_EQ(p.a_play[1], 2);   // A's middle play is left out
    CHECK_EQ(p.b_play[0], 0);
    CHECK_EQ(p.b_play[1], 1);
    CHECK_EQ(p.seg[0].start, 500);
    CHECK_EQ(p.seg[0].end, 2000);   // a play still ends at the next play's marker
    CHECK_EQ(p.seg[2].start, 3500);
    CHECK_EQ(p.seg[2].end, 5000);
    CHECK_EQ(p.seg[3].start, 1300);
    CHECK_EQ(p.seg[3].end, 3000);
    CHECK_EQ(p.total, 1500 + 1000 + 1500 + 1700);

    program_set(&p, &b, &a);   // the other way round: B chosen, so it plays first
    CHECK_EQ(p.a_play[1], 1);
    CHECK_EQ(p.b_play[1], 2);
    CHECK_EQ(p.seg[0].start, 300);
}

static void test_set_edge_cases(void)
{
    const uint32_t ma[] = {500, 2000, 3500};
    tune_info_t a = tune(1, 5000, 3, ma), plain = tune(2, 3000, 0, NULL);
    program_t p;
    CHECK(program_set(&p, &a, &plain));   // a tune without markers is one play: the whole file
    CHECK_EQ(p.section_count, 1);
    CHECK_EQ(p.a_play[0], 0);           // one shared play: the first of each
    CHECK_EQ(p.seg[0].start, 500);
    CHECK_EQ(p.seg[0].end, 2000);
    CHECK_EQ(p.seg[1].start, 0);
    CHECK_EQ(p.seg[1].end, 3000);
    CHECK_EQ(p.total, 4500);

    tune_info_t other_rate = tune(3, 3000, 0, NULL);
    other_rate.sample_rate = 2000;
    CHECK(!program_set(&p, &a, &other_rate));   // refused: falls back to A alone
    CHECK(!p.is_set);
    CHECK_EQ(p.total, 5000);
}

static void test_resume(void)
{
    const uint32_t ma[] = {500, 2000}, mb[] = {300, 1300};
    tune_info_t a = tune(1, 5000, 2, ma), b = tune(2, 3000, 2, mb);
    program_t p;
    program_set(&p, &a, &b);
    CHECK_EQ(program_resume_sample(&p, 2600, 1000), 2600);     // in B's part of section 0
    CHECK_EQ(program_resume_sample(&p, p.total, 1000), 0);     // saved at the end: from the start
    program_single(&p, &a);
    CHECK_EQ(program_resume_sample(&p, 4999, 1000), 4999);
    CHECK_EQ(program_resume_sample(&p, 5000, 1000), 500);      // as resume_find: the first marker
}

int main(void)
{
    test_single_equals_speed_at();
    test_set_three_and_three();
    test_set_three_and_two();
    test_set_edge_cases();
    test_resume();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
