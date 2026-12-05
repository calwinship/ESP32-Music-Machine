// Player task: INDEX.BIN -> program (one tune, or a set of two: logic/program.h) -> exact seek -> MP3 frames ->
// esp_audio_codec -> output (audio_out: the jack, or the Bluetooth speaker through the ESP32), driven by a command
// queue (tap, knob seek, tune change). The decisions (index checks, seek maths, which decoded samples to keep, player
// state, fades, how a set is put together) are in components/logic (host-tested); this file only moves bytes between
// files, decoders and driver.
// The loop never stops: while paused or after the end it writes silence, which keeps the DAC clocked and means a
// stall in this task is always visible as an underrun. On the speaker, pause/seek/tune change cut the ESP32's buffer
// (about 0.3 s) instead of ramping, so they take effect at once; a pause steps back by what was cut.
//
// Sets: each tune has its own "lane" (open file, MP3 decoder, frame gate): lane 0 = the chosen tune (A), lane 1 = its
// partner (B). The program switches lane at every A -> B and B -> A point. To make that switch quick, the lane that
// plays next is prepared during the last PREPARE_MS of the current stretch: seeked, then fed one pre-roll frame per
// loop until the next frame it decodes is the one holding the first sample to play. The switch itself is then just a
// 5 ms ramp down, HANDOVER_GAP_MS of silence (a breath between the tunes, user's request), and a fade in.
#include "player_task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_out.h"
#include "bsp/bsp.h"
#include "decoder/impl/esp_mp3_dec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "logic/controls.h"
#include "logic/prefs.h"
#include "logic/program.h"

static const char *TAG = "player";

#define PLAYER_STACK      (8 * 1024)
#define PLAYER_PRIO       5            // above LVGL (2): audio must never wait for the display
#define PLAYER_CORE       1
#define READ_CHUNK        4096
#define MAX_FRAME_SAMPLES 1152
#define SILENCE_SAMPLES   480          // silence written per loop while paused/ended (11 ms at 44.1 kHz)
#define CMD_QUEUE_LEN     16
#define INDEX_PATH        BSP_TUNES_PATH "/INDEX.BIN"
#define PREPARE_MS        1500         // set: start preparing the next lane this long before the switch (pre-roll
                                       // is at most ~1 s of frames, one frame per loop)
#define SELECT_SET        0x10000      // CMD_SELECT arg: tune index | SELECT_SET to play it as its set
#define HANDOVER_GAP_MS   300          // set: silence between one tune's play and the other's (user: "a tiny gap,
                                       // less than half a second", 2026-12-03). Not counted in the set's time

typedef enum { CMD_TAP, CMD_RESTART_SPEED, CMD_SPEED, CMD_SEEK, CMD_SELECT } cmd_type_t;
typedef struct {
    cmd_type_t type;
    int32_t arg;
} cmd_t;

typedef struct {
    FILE *f;
    uint8_t buf[READ_CHUNK];
    size_t len, pos;
    bool eof;
} reader_t;

// One tune's file, its decoder and the gate that says which decoded samples to keep.
typedef struct {
    reader_t reader;
    void *dec;
    frame_gate_t gate;
    int8_t seg;         // program segment this lane is set up to play (-1 = none)
    bool ready;         // pre-roll done: the next frame it decodes holds the segment's first sample
    uint16_t preroll;   // pre-roll frames decoded while preparing (for the log)
} lane_t;

static TaskHandle_t s_task;
static QueueHandle_t s_cmds;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static player_status_t s_status = {.title = "loading...", .state = PLAYER_IDLE};

// Player state: touched only by the player task.
static int16_t s_pcm[MAX_FRAME_SAMPLES * 2];   // decoder output (up to stereo), downmixed in place to mono
static int16_t s_ramp[FADE_SAMPLES];
static tune_index_t s_ix;
static lane_t s_lane[2];        // [0] = the chosen tune (A), [1] = its partner (B, only in a set)
static tune_info_t s_part[2];   // the tunes the lanes read
static uint16_t s_part_i[2];    // their indexes
static program_t s_prog;        // what is playing: positions below (s_pl) are program samples
static uint8_t s_seg;           // program segment playing
static uint8_t s_shown_part = 0xFF;   // part whose title the status has
static uint32_t s_gap_left;     // set: samples of silence still to write before the next tune's play
static player_t s_pl;
static int16_t s_last_out;      // last sample written (before gain); the fade-out ramp starts here
static uint32_t s_fade_done = FADE_SAMPLES;
static unsigned s_decode_errors, s_preroll_errors, s_frames;
static uint32_t s_rate;         // output rate (all tunes must share it)
static bool s_resume, s_resume_set;
static uint32_t s_resume_id, s_resume_ms, s_resume_lib;
static tune_library_t s_lib;    // the chosen tune's library
static uint8_t s_lib_i;
static volatile uint8_t s_start_speed = SPEED_PREF_DEFAULT;   // set by the UI
static volatile uint8_t s_autoplay = AUTOPLAY_OFF;             // set by the UI

// ---- commands and status ------------------------------------------------------------------------------------
static void send(cmd_type_t type, int32_t arg)
{
    const cmd_t c = {type, arg};
    if (s_cmds && xQueueSend(s_cmds, &c, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full: dropped");
    }
}

void player_task_tap(void) { send(CMD_TAP, 0); }
void player_task_restart_speed(void) { send(CMD_RESTART_SPEED, 0); }
void player_task_play_speed(uint8_t index) { send(CMD_SPEED, index); }
void player_task_seek(int32_t clicks) { send(CMD_SEEK, clicks); }
void player_task_select_tune(uint16_t tune, bool set) { send(CMD_SELECT, tune | (set ? SELECT_SET : 0)); }
void player_task_set_start_speed(uint8_t pref) { s_start_speed = pref; }
void player_task_set_autoplay(uint8_t mode) { s_autoplay = mode < AUTOPLAY_COUNT ? mode : AUTOPLAY_OFF; }

// Where a newly chosen tune (or set) starts: the start of the start speed's section (logic/prefs.h).
static uint32_t start_sample(void)
{
    return program_play_start(&s_prog, speed_pref_section(s_start_speed, s_prog.section_count));
}

static volatile bool s_index_ready;

bool player_tune_brief(uint16_t tune, player_tune_brief_t *out)
{
    tune_info_t t;   // tune_index_get only reads the (now constant) index buffer: safe from other tasks
    if (!s_index_ready || !tune_index_get(&s_ix, tune, &t)) {
        return false;
    }
    speed_t sp;
    speed_at(&t, 0, &sp);
    strlcpy(out->title, t.title, sizeof(out->title));
    strlcpy(out->artist, t.artist, sizeof(out->artist));
    out->colour = t.colour;
    out->icon = t.icon;
    out->total_ms = (uint32_t)((uint64_t)t.total_samples * 1000u / t.sample_rate);
    out->speed_count = sp.count;
    strlcpy(out->image, t.image, sizeof(out->image));
    uint16_t b;
    tune_library_t lib;
    tune_index_library(&s_ix, tune_index_library_of(&s_ix, tune), &lib);
    out->partner = t.partner_id && tune_index_find_in(&s_ix, t.partner_id, lib.first, lib.count, &b) ? (int16_t)b
                                                                                                    : -1;
    return true;
}

bool player_library(uint8_t li, tune_library_t *out)
{
    return s_index_ready && tune_index_library(&s_ix, li, out);
}

void player_status_get(player_status_t *out)
{
    taskENTER_CRITICAL(&s_lock);
    *out = s_status;
    taskEXIT_CRITICAL(&s_lock);
}

static uint32_t tune_ms(uint32_t samples)
{
    return s_rate ? (uint32_t)((uint64_t)samples * 1000u / s_rate) : 0;
}

// What the screen shows (and the resume point saves) is the position being heard: on the speaker that is behind
// the decoder by what the ESP32 still has buffered.
static void status_update(bool title)
{
    uint32_t unplayed = s_pl.state == PLAYER_PLAYING ? audio_out_unplayed() : 0;
    uint32_t heard = s_pl.position > unplayed ? s_pl.position - unplayed : 0;
    uint32_t ts;
    uint8_t part = s_prog.seg[program_locate(&s_prog, heard, &ts)].part;   // in a set: whose tune is heard
    const tune_info_t *t = &s_part[part];
    speed_t sp;
    program_section_at(&s_prog, heard, &sp);
    uint16_t permille = speed_permille(&sp, heard);
    uint32_t bounds[TUNE_INDEX_MAX_MARKERS + 1] = {0}, hand[TUNE_INDEX_MAX_MARKERS] = {0};
    for (uint8_t i = 0; i <= sp.count && i <= TUNE_INDEX_MAX_MARKERS; i++) {
        bounds[i] = tune_ms(s_prog.section_start[i]);
        if (s_prog.is_set && i < sp.count) {
            hand[i] = tune_ms(s_prog.handover[i]);
        }
    }
    bool new_title = title || part != s_shown_part;
    s_shown_part = part;
    taskENTER_CRITICAL(&s_lock);
    if (new_title) {
        strlcpy(s_status.title, t->title, sizeof(s_status.title));
        strlcpy(s_status.artist, t->artist, sizeof(s_status.artist));
    }
    s_status.tune_id = s_part[0].tune_id;
    s_status.icon = t->icon;
    s_status.colour = t->colour;
    strlcpy(s_status.image, t->image, sizeof(s_status.image));
    s_status.heard = s_part_i[part];
    s_status.elapsed_ms = tune_ms(heard);
    s_status.total_ms = tune_ms(s_prog.total);
    s_status.state = s_pl.state;
    s_status.tune = s_part_i[0];
    s_status.tune_count = s_ix.count;
    s_status.library = s_lib_i;
    s_status.library_count = s_ix.library_count;
    s_status.library_id = s_lib.id;
    s_status.lib_first = s_lib.first;
    s_status.lib_count = s_lib.count;
    s_status.set = s_prog.is_set;
    s_status.partner = s_prog.is_set ? s_part_i[1] : 0;
    s_status.speed = sp.index;
    s_status.speed_count = sp.count;
    s_status.speed_permille = permille;
    memcpy(s_status.speed_bounds_ms, bounds, sizeof(bounds));
    memcpy(s_status.handover_ms, hand, sizeof(hand));
    taskEXIT_CRITICAL(&s_lock);
}

static const char *speed_label(uint8_t index, uint8_t count, char *buf, size_t n)
{
    const char *name = speed_name(index, count);
    if (name && *name) {
        return name;
    }
    snprintf(buf, n, "%u/%u", (unsigned)index + 1u, (unsigned)count);
    return buf;
}

static void status_error(const char *msg)
{
    taskENTER_CRITICAL(&s_lock);
    strlcpy(s_status.title, msg, sizeof(s_status.title));
    s_status.artist[0] = '\0';
    s_status.state = PLAYER_ERROR;
    taskEXIT_CRITICAL(&s_lock);
}

// "m:ss.cc" for logs
static const char *log_time(char *buf, size_t n, uint32_t ms)
{
    char mmss[16];
    text_mmss(mmss, sizeof(mmss), ms);
    snprintf(buf, n, "%s.%02u", mmss, (unsigned)(ms % 1000u / 10u));
    return buf;
}

// ---- file reading -------------------------------------------------------------------------------------------
static bool reader_fill(reader_t *r, size_t need)
{
    if (r->len - r->pos >= need) {
        return true;
    }
    memmove(r->buf, r->buf + r->pos, r->len - r->pos);
    r->len -= r->pos;
    r->pos = 0;
    while (!r->eof && r->len < need) {
        size_t n = fread(r->buf + r->len, 1, sizeof(r->buf) - r->len, r->f);
        if (n == 0) {
            r->eof = true;
        }
        r->len += n;
    }
    return r->len >= need;
}

// Next whole frame (valid until the next call), or NULL: *bad is false at a clean end of file.
static const uint8_t *reader_next_frame(reader_t *r, uint32_t *flen, bool *bad)
{
    *bad = false;
    if (!reader_fill(r, 4)) {
        *bad = r->len != r->pos;
        return NULL;
    }
    uint32_t n = mp3_frame_len(r->buf + r->pos);
    if (!n || !reader_fill(r, n)) {
        *bad = true;
        return NULL;
    }
    const uint8_t *p = r->buf + r->pos;
    r->pos += n;
    *flen = n;
    return p;
}

static bool reader_seek(reader_t *r, uint32_t offset)
{
    r->len = r->pos = 0;
    r->eof = false;
    return r->f && fseek(r->f, (long)offset, SEEK_SET) == 0;
}

static uint8_t *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    uint8_t *buf = NULL;
    long n = (fseek(f, 0, SEEK_END) == 0) ? ftell(f) : -1;
    if (n > 0 && fseek(f, 0, SEEK_SET) == 0) {
        buf = heap_caps_malloc((size_t)n, MALLOC_CAP_8BIT);
        if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
            free(buf);
            buf = NULL;
        }
    }
    fclose(f);
    *len = buf ? (size_t)n : 0;
    return buf;
}

// ---- output -------------------------------------------------------------------------------------------------
static void out_write(int16_t *pcm, uint32_t n)
{
    if (!n) {
        return;
    }
    fade_in(pcm, n, &s_fade_done);
    if (!audio_out_write(pcm, n)) {
        player_fail(&s_pl);
    }
    s_last_out = pcm[n - 1];
}

// Before audio stops or jumps: ramp from the last sample to silence, and fade in whatever comes next.
// On the speaker: cut = drop its buffer now (it fades out); else (end of tune) let it play out. Returns the samples
// that were cut unplayed (0 on the jack).
static uint32_t out_break(bool cut)
{
    if (audio_out_on_speaker()) {
        uint32_t dropped = 0;
        if (cut) {
            dropped = audio_out_cut();
        } else {
            audio_out_drain();
        }
        s_last_out = 0;
        s_fade_done = 0;
        return dropped;
    }
    if (s_last_out) {   // jack: the ramp goes straight to I2S
        fade_ramp_to_zero(s_last_out, s_ramp, FADE_SAMPLES);
        bsp_audio_write_mono(s_ramp, FADE_SAMPLES);
        s_last_out = 0;
    }
    s_fade_done = 0;
    return 0;
}

// ---- lanes: decoding one tune's file ------------------------------------------------------------------------
// Decode one frame with this lane's decoder into s_pcm (mono). Returns the samples decoded (0 on an error).
static uint32_t decode(lane_t *l, const uint8_t *frame, uint32_t flen, bool preroll)
{
    char a[24];
    esp_audio_dec_in_raw_t raw = {.buffer = (uint8_t *)frame, .len = flen};
    esp_audio_dec_out_frame_t out = {.buffer = (uint8_t *)s_pcm, .len = sizeof(s_pcm)};
    esp_audio_dec_info_t info = {0};
    esp_audio_err_t err = esp_mp3_dec_decode(l->dec, &raw, &out, &info);
    if (err == ESP_AUDIO_ERR_OK) {
        uint32_t ch = info.channel ? info.channel : 1;
        uint32_t samples = out.decoded_size / (2u * ch);
        if (ch == 2) {
            for (uint32_t i = 0; i < samples; i++) {
                s_pcm[i] = (int16_t)(((int32_t)s_pcm[2 * i] + s_pcm[2 * i + 1]) / 2);
            }
        }
        return samples;
    }
    if (preroll) {
        s_preroll_errors++;   // expected: the bit reservoir before the seek point is missing
    } else if (s_decode_errors++ < 10) {
        ESP_LOGE(TAG, "decode error %d at %s", (int)err, log_time(a, sizeof(a), tune_ms(s_pl.position)));
    }
    return 0;
}

// Point lane `part` at sample `tune_sample` of its tune: reposition the file, reset the decoder, re-arm the gate.
static bool lane_seek(uint8_t part, uint32_t tune_sample)
{
    lane_t *l = &s_lane[part];
    seek_plan_t plan;
    l->ready = false;
    l->preroll = 0;
    if (!seek_plan(&s_part[part], tune_sample, &plan) || !reader_seek(&l->reader, plan.byte_offset)) {
        ESP_LOGE(TAG, "seek to sample %u of %s failed", (unsigned)tune_sample, s_part[part].file_name);
        return false;
    }
    esp_mp3_dec_reset(l->dec);
    frame_gate_init(&l->gate, &plan);
    return true;
}

// Preparing a lane: decode one pre-roll frame (its output is thrown away; it only fills the decoder's memory).
// Returns false once there is no more pre-roll (or the file ended): then l->ready says whether it is ready.
static bool lane_preroll_step(lane_t *l)
{
    if (!frame_gate_in_preroll(&l->gate)) {
        l->ready = true;
        return false;
    }
    uint32_t flen, first;
    bool bad;
    const uint8_t *frame = reader_next_frame(&l->reader, &flen, &bad);
    if (!frame) {
        return false;
    }
    frame_gate_next(&l->gate, decode(l, frame, flen, true), &first);
    l->preroll++;
    return true;
}

// ---- seeking and programs -----------------------------------------------------------------------------------
// Jump to program sample `pos`: set up the lane of the segment it is in. Keeps the play state.
static bool jump_to(uint32_t pos)
{
    uint32_t ts;
    uint8_t seg = program_locate(&s_prog, pos, &ts);
    uint8_t part = s_prog.seg[seg].part;
    if (!lane_seek(part, ts)) {
        player_fail(&s_pl);
        return false;
    }
    s_lane[part].seg = (int8_t)seg;
    s_lane[part ^ 1u].seg = -1;   // whatever the other lane had prepared is not next any more
    s_seg = seg;
    s_gap_left = 0;               // a jump skips any gap still to come
    player_seek(&s_pl, pos);
    return true;
}

static void lanes_close(void)
{
    for (int i = 0; i < 2; i++) {
        if (s_lane[i].reader.f) {
            fclose(s_lane[i].reader.f);
            s_lane[i].reader.f = NULL;
        }
        s_lane[i].seg = -1;
    }
}

// "1, 3" (1-based) for the log
static const char *plays_text(const uint8_t *plays, uint8_t n, char *buf, size_t size)
{
    buf[0] = 0;
    for (uint8_t i = 0; i < n; i++) {
        size_t used = strlen(buf);
        snprintf(buf + used, size - used, "%s%u", i ? ", " : "", (unsigned)plays[i] + 1u);
    }
    return buf;
}

// Open tune i (as its set with its partner if want_set and it has one), playing or paused. Starts at the start
// speed (start_sample), or (resume) at the saved position resume_ms.
static bool open_program(uint16_t i, bool want_set, bool resume, uint32_t resume_ms, bool paused)
{
    char path[48], a[24];
    lanes_close();
    if (!tune_index_get(&s_ix, i, &s_part[0])) {
        return false;
    }
    s_part_i[0] = i;
    s_shown_part = 0xFF;
    s_lib_i = tune_index_library_of(&s_ix, i);
    tune_index_library(&s_ix, s_lib_i, &s_lib);
    if (s_part[0].sample_rate != s_rate) {
        ESP_LOGE(TAG, "%s is %u Hz but the output runs at %u Hz", s_part[0].file_name,
                 (unsigned)s_part[0].sample_rate, (unsigned)s_rate);
        program_single(&s_prog, &s_part[0]);
        player_fail(&s_pl);
        status_update(true);
        return false;
    }
    uint16_t b;
    bool set = want_set && s_part[0].partner_id &&
               tune_index_find_in(&s_ix, s_part[0].partner_id, s_lib.first, s_lib.count, &b) &&
               tune_index_get(&s_ix, b, &s_part[1]) && program_set(&s_prog, &s_part[0], &s_part[1]);
    if (set) {
        s_part_i[1] = b;
    } else {
        if (want_set) {
            ESP_LOGW(TAG, "\"%s\" has no partner it can play with: playing it alone", s_part[0].title);
            resume = false;   // a saved set position means nothing for the tune alone
        }
        program_single(&s_prog, &s_part[0]);
    }
    for (uint8_t part = 0; part < (set ? 2 : 1); part++) {
        snprintf(path, sizeof(path), "%s/%s", BSP_TUNES_PATH, s_part[part].file_name);
        s_lane[part].reader.f = fopen(path, "rb");
        if (!s_lane[part].reader.f) {
            ESP_LOGE(TAG, "cannot open %s", path);
            player_fail(&s_pl);
            status_update(true);
            return false;
        }
    }
    player_start(&s_pl, s_rate, s_prog.total, 0);
    s_decode_errors = s_preroll_errors = s_frames = 0;
    uint32_t start = resume ? program_resume_sample(&s_prog, resume_ms, s_rate) : start_sample();
    if (!jump_to(start)) {
        status_update(true);
        return false;
    }
    if (paused) {
        player_toggle(&s_pl);
    }
    char total[16];
    text_mmss(total, sizeof(total), tune_ms(s_prog.total));
    if (set) {
        ESP_LOGI(TAG, "set %u/%u: \"%s\" + \"%s\" (%s, %u speeds) from %s, %s", (unsigned)i + 1, (unsigned)s_ix.count,
                 s_part[0].title, s_part[1].title, total, (unsigned)s_prog.section_count,
                 log_time(a, sizeof(a), tune_ms(s_pl.position)), player_state_name(s_pl.state));
        if (program_trimmed(&s_prog)) {
            char pa[32], pb[32];
            ESP_LOGW(TAG, "set: \"%s\" has %u plays and \"%s\" %u: using plays %s of the first and %s of the second",
                     s_part[0].title, (unsigned)s_prog.a_plays, s_part[1].title, (unsigned)s_prog.b_plays,
                     plays_text(s_prog.a_play, s_prog.section_count, pa, sizeof(pa)),
                     plays_text(s_prog.b_play, s_prog.section_count, pb, sizeof(pb)));
        }
    } else {
        ESP_LOGI(TAG, "tune %u/%u: %s \"%s\" (id %08x, %s, %u speeds) from %s, %s", (unsigned)i + 1,
                 (unsigned)s_ix.count, s_part[0].file_name, s_part[0].title, (unsigned)s_part[0].tune_id, total,
                 (unsigned)s_prog.section_count, log_time(a, sizeof(a), tune_ms(s_pl.position)),
                 player_state_name(s_pl.state));
    }
    status_update(true);
    return true;
}

// Set: during the last PREPARE_MS of a stretch, get the lane that plays next ready (one step per loop).
static void prepare_next(void)
{
    uint8_t next = (uint8_t)(s_seg + 1u);
    if (next >= s_prog.seg_count || program_seg_end(&s_prog, s_seg) - s_pl.position >
                                        seek_ms_to_sample(PREPARE_MS, s_rate)) {
        return;
    }
    uint8_t part = s_prog.seg[next].part;
    if (part == s_prog.seg[s_seg].part) {
        return;   // can't happen (a set alternates A, B, A, ...); the lane would still be busy playing
    }
    lane_t *l = &s_lane[part];
    if (l->seg != next) {
        l->seg = lane_seek(part, s_prog.seg[next].start) ? (int8_t)next : -1;   // -1: tried again at the switch
    } else if (!l->ready) {
        lane_preroll_step(l);
    }
}

// Set: the current stretch has ended; carry on in the other lane with the next one.
static void handover(void)
{
    char a[24], n[12];
    int64_t t0 = esp_timer_get_time();
    uint8_t next = (uint8_t)(s_seg + 1u), part = s_prog.seg[next].part;
    lane_t *l = &s_lane[part];
    bool ahead = l->seg == next && l->ready;
    if (l->seg != next) {
        if (!lane_seek(part, s_prog.seg[next].start)) {
            player_fail(&s_pl);
            return;
        }
        l->seg = (int8_t)next;
    }
    while (!l->ready && lane_preroll_step(l)) {
        // not prepared in time (e.g. a seek landed just before the switch): finish the pre-roll now
    }
    if (!l->ready) {
        ESP_LOGE(TAG, "%s ended during its pre-roll", s_part[part].file_name);
        player_fail(&s_pl);
        return;
    }
    // Click-free splice: the stretch just played stops mid-note, so ramp its last sample down to zero (5 ms)
    // and fade the next one in. Written like normal audio, so the speaker's buffer is not cut.
    if (s_last_out) {
        fade_ramp_to_zero(s_last_out, s_ramp, FADE_SAMPLES);
        if (!audio_out_write(s_ramp, FADE_SAMPLES)) {
            player_fail(&s_pl);
        }
    }
    s_last_out = 0;
    s_fade_done = 0;
    s_seg = next;
    s_gap_left = seek_ms_to_sample(HANDOVER_GAP_MS, s_rate);   // written by step(), a little per loop
    int64_t us = esp_timer_get_time() - t0;
    speed_t sp;
    program_section_at(&s_prog, s_pl.position, &sp);
    ESP_LOGI(TAG, "handover %s: \"%s\" -> \"%s\" at %s, %s (%u pre-roll frames), switch %u.%u ms + %u ms pause, "
                  "underruns so far %u",
             speed_label(sp.index, sp.count, n, sizeof(n)), s_part[part ^ 1u].title, s_part[part].title,
             log_time(a, sizeof(a), tune_ms(s_pl.position)), ahead ? "prepared ahead" : "NOT prepared ahead",
             (unsigned)l->preroll, (unsigned)(us / 1000), (unsigned)(us % 1000 / 100), (unsigned)HANDOVER_GAP_MS,
             (unsigned)s_pl.underruns_seen);
}

// Auto-play: the speed (section) that was playing has ended. Splice like a set's handover: ramp down, then
// HANDOVER_GAP_MS of silence (during which step() decodes the next tune's pre-roll), then the next one fades in.
static void autoplay_advance(uint8_t mode, uint8_t section)
{
    char a[24], n[12];
    speed_t sp;
    program_section_at(&s_prog, s_pl.position > 0 ? s_pl.position - 1u : 0, &sp);
    const char *was = speed_label(sp.index, sp.count, n, sizeof(n));
    uint16_t from = s_part_i[0];
    if (s_last_out) {
        fade_ramp_to_zero(s_last_out, s_ramp, FADE_SAMPLES);
        if (!audio_out_write(s_ramp, FADE_SAMPLES)) {
            player_fail(&s_pl);
            return;
        }
    }
    s_last_out = 0;
    s_fade_done = 0;
    if (mode == AUTOPLAY_REPEAT) {
        if (!jump_to(program_play_start(&s_prog, section))) {
            return;
        }
        if (s_pl.state != PLAYER_PLAYING) {
            player_toggle(&s_pl);   // ended -> paused by the jump -> playing
        }
    } else {
        // Next / Shuffle: single tunes, like the Shuffle page was; within the tune's library.
        uint16_t next = autoplay_next_tune(mode, s_lib.first, s_lib.count, from, esp_random());
        if (!open_program(next, false, false, 0, false)) {
            return;
        }
    }
    s_gap_left = seek_ms_to_sample(HANDOVER_GAP_MS, s_rate);
    ESP_LOGI(TAG, "auto-play (%s): %s of tune %u ended -> tune %u from %s, underruns so far %u", autoplay_name(mode),
             was, (unsigned)from + 1u, (unsigned)s_part_i[0] + 1u, log_time(a, sizeof(a), tune_ms(s_pl.position)),
             (unsigned)s_pl.underruns_seen);
}

static void handle(const cmd_t *c)
{
    char a[24], b[24];
    switch (c->type) {
    case CMD_TAP:
        if (s_pl.state == PLAYER_ENDED) {
            jump_to(start_sample());                   // -> paused at the start speed
            player_toggle(&s_pl);                      // -> playing
            s_fade_done = 0;
            ESP_LOGI(TAG, "restart from %s (tap)", log_time(a, sizeof(a), tune_ms(s_pl.position)));
        } else if (s_pl.state == PLAYER_PLAYING || s_pl.state == PLAYER_PAUSED) {
            uint32_t dropped = 0;
            if (s_pl.state == PLAYER_PLAYING) {
                dropped = out_break(true);
            } else {
                s_fade_done = 0;
            }
            if (dropped) {   // speaker: resume from what was actually heard, not from what was decoded
                jump_to(s_pl.position > dropped ? s_pl.position - dropped : 0);
            }
            player_toggle(&s_pl);
            ESP_LOGI(TAG, "%s at %s (tap)", s_pl.state == PLAYER_PAUSED ? "paused" : "resumed",
                     log_time(a, sizeof(a), tune_ms(s_pl.position)));
        }
        break;
    case CMD_SEEK: {
        if (s_pl.state != PLAYER_PLAYING && s_pl.state != PLAYER_PAUSED && s_pl.state != PLAYER_ENDED) {
            break;
        }
        uint32_t from = s_pl.position;
        uint32_t to = seek_target(from, c->arg, s_rate, s_prog.total);
        if (s_pl.state == PLAYER_PLAYING) {
            out_break(true);
        }
        if (jump_to(to)) {
            ESP_LOGI(TAG, "seek %+d click(s): %s -> %s (sample %u, %s%s)", (int)c->arg,
                     log_time(a, sizeof(a), tune_ms(from)), log_time(b, sizeof(b), tune_ms(s_pl.position)),
                     (unsigned)s_pl.position, player_state_name(s_pl.state),
                     s_prog.is_set ? (s_prog.seg[s_seg].part ? ", in the second tune" : ", in the first tune") : "");
        }
        break;
    }
    case CMD_RESTART_SPEED:
    case CMD_SPEED: {
        if (s_pl.state != PLAYER_PLAYING && s_pl.state != PLAYER_PAUSED && s_pl.state != PLAYER_ENDED) {
            break;
        }
        speed_t sp;
        program_section_at(&s_prog, s_pl.position, &sp);
        int32_t want = c->type == CMD_SPEED ? c->arg : sp.index;   // absolute: two quick taps can't overshoot
        want = want < 0 ? 0 : want >= sp.count ? sp.count - 1 : want;
        uint32_t from = s_pl.position;
        if (s_pl.state == PLAYER_PLAYING) {
            out_break(true);
        }
        if (!jump_to(program_play_start(&s_prog, (uint8_t)want))) {
            break;
        }
        if (s_pl.state != PLAYER_PLAYING) {
            player_toggle(&s_pl);   // paused (or ended -> paused by the jump) -> playing
            s_fade_done = 0;
        }
        char n1[12], n2[12];
        ESP_LOGI(TAG, "%s: %s %s -> %s %s (%s)", c->type == CMD_SPEED ? "speed" : "restart speed",
                 speed_label(sp.index, sp.count, n1, sizeof(n1)), log_time(a, sizeof(a), tune_ms(from)),
                 speed_label((uint8_t)want, sp.count, n2, sizeof(n2)), log_time(b, sizeof(b), tune_ms(s_pl.position)),
                 player_state_name(s_pl.state));
        break;
    }
    case CMD_SELECT: {
        int32_t tune = c->arg & 0xFFFF;
        bool set = (c->arg & SELECT_SET) != 0;
        if (tune >= s_ix.count) {
            break;
        }
        if (s_pl.state == PLAYER_PLAYING) {
            out_break(true);
        }
        ESP_LOGI(TAG, "tune chosen from the list: %d%s", (int)tune + 1, set ? " (set)" : "");
        open_program((uint16_t)tune, set, false, 0, false);
        s_fade_done = 0;
        break;
    }
    }
}

// One decoded frame (or silence when not playing).
static void step(void)
{
    char a[24];
    if (s_pl.state != PLAYER_PLAYING) {
        audio_out_silence(SILENCE_SAMPLES);
        return;
    }
    if (s_gap_left) {   // the pause between two tunes (set, auto-play), in small pieces so commands stay quick
        lane_t *gl = &s_lane[s_prog.seg[s_seg].part];
        if (!gl->ready) {
            lane_preroll_step(gl);   // a jump just before the pause: use it to decode the pre-roll (no gap later)
        }
        uint32_t n = s_gap_left < SILENCE_SAMPLES ? s_gap_left : SILENCE_SAMPLES;
        static int16_t zeros[SILENCE_SAMPLES];
        if (!audio_out_write(zeros, n)) {
            player_fail(&s_pl);
        }
        s_gap_left -= n;
        return;
    }
    lane_t *l = &s_lane[s_prog.seg[s_seg].part];
    uint32_t flen;
    bool bad;
    const uint8_t *frame = reader_next_frame(&l->reader, &flen, &bad);
    if (!frame) {
        ESP_LOGE(TAG, "%s at %s, %u samples short of the end", bad ? "bad MP3 data" : "file ended",
                 log_time(a, sizeof(a), tune_ms(s_pl.position)), (unsigned)(s_pl.total_samples - s_pl.position));
        player_fail(&s_pl);
        return;
    }
    uint32_t samples = decode(l, frame, flen, frame_gate_in_preroll(&l->gate));
    s_frames++;
    uint32_t first;
    uint32_t keep = frame_gate_next(&l->gate, samples, &first);
    uint32_t seg_end = program_seg_end(&s_prog, s_seg);
    if (keep > seg_end - s_pl.position) {
        keep = seg_end - s_pl.position;   // the rest of this frame is the next play of this tune: not in the set
    }
    uint8_t mode = s_autoplay;
    speed_t sec;
    program_section_at(&s_prog, s_pl.position, &sec);
    if (mode != AUTOPLAY_OFF && keep > sec.end - s_pl.position) {
        keep = sec.end - s_pl.position;   // auto-play: only to the end of this speed
    }
    keep = player_accept(&s_pl, keep);
    out_write(s_pcm + first, keep);
    if (mode != AUTOPLAY_OFF && (s_pl.position >= sec.end || s_pl.state == PLAYER_ENDED)) {
        autoplay_advance(mode, sec.index);
        return;
    }
    if (s_pl.state == PLAYER_ENDED) {
        out_break(false);
        char b[24];
        ESP_LOGI(TAG, "ended at %s: %u frames, underruns %u, decode errors %u (pre-roll %u). Tap to play again",
                 log_time(b, sizeof(b), tune_ms(s_pl.position)), s_frames, (unsigned)s_pl.underruns_seen,
                 s_decode_errors, s_preroll_errors);
        return;
    }
    if (s_pl.state == PLAYER_PLAYING && s_pl.position >= seg_end && s_seg + 1u < s_prog.seg_count) {
        handover();
    } else {
        prepare_next();
    }
}

static void player_task(void *arg)
{
    (void)arg;
    size_t len = 0;
    uint8_t *data = load_file(INDEX_PATH, &len);
    tune_index_err_t err = data ? tune_index_open(&s_ix, data, len) : TUNE_INDEX_ERR_SIZE;
    if (!data || err != TUNE_INDEX_OK || s_ix.count == 0 || !tune_index_get(&s_ix, 0, &s_part[0])) {
        ESP_LOGE(TAG, "%s: %s", INDEX_PATH, data ? (err ? tune_index_err_str(err) : "no tunes") : "cannot read");
        status_error("No tunes: run ./sync-tunes");
        vTaskSuspend(NULL);
    }
    ESP_LOGI(TAG, "%s: %u tunes (index v%u)", INDEX_PATH, s_ix.count, (unsigned)s_ix.version);
    for (uint8_t i = 0; i < s_ix.library_count && s_ix.version >= 5; i++) {
        tune_library_t l;
        tune_index_library(&s_ix, i, &l);
        ESP_LOGI(TAG, "library %u: \"%s\" (id %08x), tunes %u-%u", (unsigned)i + 1u, l.name, (unsigned)l.id,
                 (unsigned)l.first + 1u, (unsigned)(l.first + l.count));
    }
    for (int i = 0; i < 2; i++) {   // one decoder per lane, so the next tune of a set can be prepared ahead
        if (esp_mp3_dec_open(NULL, 0, &s_lane[i].dec) != ESP_AUDIO_ERR_OK) {
            status_error("decoder failed");
            vTaskSuspend(NULL);
        }
        s_lane[i].seg = -1;
    }
    s_rate = s_part[0].sample_rate;
    if (!audio_out_init(s_rate)) {
        status_error("audio init failed");
        vTaskSuspend(NULL);
    }
    player_init(&s_pl);
    s_index_ready = true;
    uint16_t tune;
    uint8_t li;
    tune_library_t rl;
    bool in_lib = s_resume && tune_index_find_library(&s_ix, s_resume_lib, &li) && tune_index_library(&s_ix, li, &rl) &&
                  tune_index_find_in(&s_ix, s_resume_id, rl.first, rl.count, &tune);
    if (in_lib || (s_resume && tune_index_find(&s_ix, s_resume_id, &tune))) {
        ESP_LOGI(TAG, "resuming tune id %08x%s at %u ms (paused)", (unsigned)s_resume_id,
                 s_resume_set ? " as its set" : "", (unsigned)s_resume_ms);
        open_program(tune, s_resume_set, true, s_resume_ms, true);
    } else {
        if (s_resume) {
            ESP_LOGW(TAG, "saved tune id %08x at %u ms is not in the index any more: first tune", (unsigned)s_resume_id,
                     (unsigned)s_resume_ms);
        }
        open_program(0, false, false, 0, false);
    }

    for (;;) {
        cmd_t c;
        while (xQueueReceive(s_cmds, &c, 0) == pdTRUE) {
            handle(&c);
        }
        step();
        for (uint32_t n = player_new_underruns(&s_pl, audio_out_underruns()); n; n--) {
            char a[24];
            ESP_LOGW(TAG, "UNDERRUN #%u at %s", (unsigned)(s_pl.underruns_seen - n + 1),
                     log_time(a, sizeof(a), tune_ms(s_pl.position)));
        }
        if (s_pl.state == PLAYER_PLAYING && player_log_due(&s_pl)) {
            char now[16], total[16];
            text_mmss(now, sizeof(now), tune_ms(s_pl.position));
            text_mmss(total, sizeof(total), tune_ms(s_prog.total));
            ESP_LOGI(TAG, "pos %s / %s underruns %u", now, total, (unsigned)s_pl.underruns_seen);
        }
        status_update(false);
    }
}

void player_task_start(bool resume, uint32_t resume_library_id, uint32_t resume_tune_id, uint32_t resume_ms,
                       bool resume_set)
{
    s_resume = resume;
    s_resume_lib = resume_library_id;
    s_resume_id = resume_tune_id;
    s_resume_ms = resume_ms;
    s_resume_set = resume_set;
    s_cmds = xQueueCreate(CMD_QUEUE_LEN, sizeof(cmd_t));
    xTaskCreatePinnedToCore(player_task, "player", PLAYER_STACK, NULL, PLAYER_PRIO, &s_task, PLAYER_CORE);
}
