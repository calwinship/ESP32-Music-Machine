#include "logic/program.h"

#include <string.h>

static uint8_t plays(const tune_info_t *t) { return t->marker_count ? t->marker_count : 1; }

// Stretch of play i of tune t, in its own samples: its marker to the next marker (or the end of the file).
static void play_span(const tune_info_t *t, uint8_t i, uint32_t *start, uint32_t *end)
{
    *start = speed_start(t, i);
    *end = (uint32_t)(i + 1u) < t->marker_count ? speed_start(t, (uint8_t)(i + 1u)) : t->total_samples;
}

void program_single(program_t *p, const tune_info_t *t)
{
    memset(p, 0, sizeof(*p));
    p->seg_count = 1;
    p->seg[0] = (program_seg_t){.part = 0, .start = 0, .end = t->total_samples, .at = 0};
    p->section_count = plays(t);
    p->a_plays = p->section_count;
    for (uint8_t i = 0; i < p->section_count; i++) {
        p->play_start[i] = speed_start(t, i);
        p->section_start[i] = i ? p->play_start[i] : 0;   // the lead-in counts as section 0, as in speed_at
        p->a_play[i] = i;
    }
    p->total = t->total_samples;
    p->section_start[p->section_count] = p->total;
}

bool program_set(program_t *p, const tune_info_t *a, const tune_info_t *b)
{
    program_single(p, a);
    if (a->sample_rate != b->sample_rate) {
        return false;
    }
    uint8_t na = plays(a), nb = plays(b), k = na < nb ? na : nb;
    memset(p, 0, sizeof(*p));
    p->is_set = true;
    p->a_plays = na;
    p->b_plays = nb;
    p->section_count = k;
    uint32_t at = 0;
    for (uint8_t j = 0; j < k; j++) {
        bool last = j == k - 1u && k > 1;   // last with last; the rest first with first
        p->a_play[j] = last ? (uint8_t)(na - 1u) : j;
        p->b_play[j] = last ? (uint8_t)(nb - 1u) : j;
        for (uint8_t part = 0; part < 2; part++) {
            program_seg_t *s = &p->seg[p->seg_count++];
            s->part = part;
            play_span(part ? b : a, part ? p->b_play[j] : p->a_play[j], &s->start, &s->end);
            s->at = at;
            if (part) {
                p->handover[j] = at;
            } else {
                p->section_start[j] = p->play_start[j] = at;
            }
            at += s->end - s->start;
        }
    }
    p->total = at;
    p->section_start[k] = at;
    return true;
}

bool program_trimmed(const program_t *p)
{
    return p->is_set && p->a_plays != p->b_plays;
}

uint32_t program_seg_end(const program_t *p, uint8_t s)
{
    return p->seg[s].at + (p->seg[s].end - p->seg[s].start);
}

uint8_t program_locate(const program_t *p, uint32_t pos, uint32_t *tune_sample)
{
    if (pos >= p->total) {
        pos = p->total ? p->total - 1u : 0;
    }
    uint8_t s = 0;
    while (s + 1u < p->seg_count && pos >= p->seg[s + 1u].at) {
        s++;
    }
    *tune_sample = p->seg[s].start + (pos - p->seg[s].at);
    return s;
}

void program_section_at(const program_t *p, uint32_t pos, speed_t *out)
{
    out->count = p->section_count;
    out->index = 0;
    for (uint8_t i = 1; i < p->section_count; i++) {
        if (pos >= p->section_start[i]) {
            out->index = i;
        }
    }
    out->start = p->play_start[out->index];
    out->end = p->section_start[out->index + 1u];
}

uint32_t program_play_start(const program_t *p, uint8_t i)
{
    return p->play_start[i < p->section_count ? i : p->section_count - 1u];
}

uint32_t program_resume_sample(const program_t *p, uint32_t position_ms, uint32_t sample_rate)
{
    uint32_t s = seek_ms_to_sample(position_ms, sample_rate);
    return s < p->total ? s : p->play_start[0];   // saved at the end (or it got shorter): from the first section
}
