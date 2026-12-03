// UART link to the ESP32-U4WDH (protocol: logic/chip_link.h), which sends our audio to a Bluetooth speaker.
//
// Link task: pings the ESP32 at the boot rate, moves both chips to CHIP_LINK_BAUD_RUN, checks the line with a short
// echo test, then reads status frames and pings as a keep-alive. If nothing arrives for LINK_LOST_MS (e.g. the ESP32
// was reset or reflashed) it goes back to the boot rate and starts over.
// Audio (player task only, through audio_out.c): esp32_link_audio_write numbers every sample and sends 'A' frames
// while chip_link_audio_room allows, waiting for status frames otherwise.
// Speaker page (UI task): requests (on/off, scan, choose) are only recorded here; the link task sends them, so only
// two tasks ever send (link task: s_txbuf, player task: s_audio_frame). Replies ('i', 'd', 'n') land in s_spk.
#include "esp32_link.h"

#include <string.h>

#include "bsp/bsp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "logic/chip_link.h"
#include "logic/link.h"

static const char *TAG = "esp32";

#define TASK_STACK    4096
#define TASK_PRIO     6         // above the player (5): status frames must keep flowing while it waits on them
#define REPLY_MS      300
#define ECHO_MS       100
#define ECHO_FRAMES   20        // line check after each rate change (20 KB each way, ~0.2 s)
#define ECHO_SIZE     1024
#define LINK_LOST_MS  1000      // no frame at all for this long: the ESP32 is gone or restarted
#define STATUS_MAX_MS 300       // status older than this: not streaming
#define STALL_MS      500       // no room for this long while "streaming": give up on the speaker
#define RETRY_MS      2000

// ---- link task state -----------------------------------------------------------------------------------------
static uint8_t s_rxbuf[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD];
static uint8_t s_txbuf[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD];
static uint8_t s_payload[CHIP_LINK_MAX_PAYLOAD];
static uint8_t s_in[256];
static size_t s_in_n, s_in_off;   // bytes read but not yet fed to s_rx
static link_rx_t s_rx;

// ---- shared (link task writes, player task reads) -------------------------------------------------------------
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static chip_link_status_t s_st;
static int64_t s_st_us;             // when s_st arrived
static bool s_up;                   // handshake done, link at the run rate
static uint32_t s_underruns;        // ESP32 underruns, summed over ESP32 restarts (monotonic)
static uint32_t s_underruns_last;   // last raw value from the ESP32
static SemaphoreHandle_t s_status_sem;

// Speaker page state (link task writes, UI reads; requests the other way), under s_lock.
static struct {
    chip_link_device_t current;   // 'i': the chosen speaker (name "" and addr 0 if none)
    bool have_current;
    chip_link_device_t known[CHIP_LINK_KNOWN_MAX];   // 'k': remembered devices, newest first
    uint32_t known_n;
    chip_link_device_t found[CHIP_LINK_SCAN_MAX];
    uint32_t found_n;
    bool scan_done;
    int req_on;                   // -1 none, else 0/1
    bool req_scan, req_query, req_choose;
    chip_link_device_t choose;    // with req_choose
} s_spk = {.req_on = -1};

// ---- audio writer state (player task only) --------------------------------------------------------------------
static uint32_t s_sent;   // index of the next sample we send
static uint8_t s_audio_frame[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD];
static uint8_t s_audio_payload[CHIP_LINK_MAX_PAYLOAD];

static void rx_reset(void)
{
    link_rx_init(&s_rx, s_rxbuf, sizeof s_rxbuf);
    s_in_n = s_in_off = 0;
}

static bool send(uint8_t type, const void *payload, uint32_t len)
{
    size_t n = link_encode(type, payload, len, s_txbuf, sizeof s_txbuf);
    return n && bsp_esp32_write(s_txbuf, n);
}

static bool send_u32(uint8_t type, uint32_t v)
{
    uint8_t p[4];
    link_put_u32(p, v);
    return send(type, p, 4);
}

// Next good frame within timeout_ms. The payload stays valid until the next call.
static bool wait_frame(link_frame_t *f, int timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        while (s_in_off < s_in_n) {
            size_t used;
            bool got = link_rx_feed(&s_rx, s_in + s_in_off, s_in_n - s_in_off, &used, f);
            s_in_off += used;
            if (got) {
                return true;
            }
        }
        int64_t left_ms = (deadline - esp_timer_get_time()) / 1000;
        if (left_ms <= 0) {
            return false;
        }
        s_in_n = (size_t)bsp_esp32_read(s_in, sizeof s_in, (int)left_ms);
        s_in_off = 0;
    }
}

// Waits for a frame of this type (others are skipped; the ESP32 sends status frames all the time).
static bool wait_type(uint8_t type, link_frame_t *f, int timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        int left_ms = (int)((deadline - esp_timer_get_time()) / 1000);
        if (left_ms <= 0 || !wait_frame(f, left_ms)) {
            return false;
        }
        if (f->type == type) {
            return true;
        }
    }
}

static bool ping(uint32_t *version, uint32_t *baud)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        link_frame_t f;
        if (send('P', NULL, 0) && wait_type('p', &f, REPLY_MS) && f.len >= 12) {
            *version = link_get_u32(f.payload);
            *baud = link_get_u32(f.payload + 8);
            return true;
        }
    }
    return false;
}

static bool set_rate(uint32_t baud)
{
    link_frame_t f;
    if (!send_u32('R', baud) || !wait_type('r', &f, REPLY_MS)) {
        return false;
    }
    bsp_esp32_set_baud(baud);
    rx_reset();
    vTaskDelay(pdMS_TO_TICKS(20));   // the ESP32 switches right after sending 'r'
    uint32_t v, b;
    return ping(&v, &b) && b == baud;
}

// Stop-and-wait echo of ECHO_FRAMES test frames; returns how many came back intact.
static uint32_t echo_check(void)
{
    uint32_t ok = 0;
    for (uint32_t seq = 0; seq < ECHO_FRAMES; seq++) {
        chip_link_pattern(seq, s_payload, ECHO_SIZE);
        if (!send('E', s_payload, ECHO_SIZE)) {
            continue;
        }
        link_frame_t f;
        uint32_t got;
        if (wait_type('e', &f, ECHO_MS) && chip_link_pattern_ok(f.payload, f.len, &got) && got == seq) {
            ok++;
        }
    }
    return ok;
}

static bool connect(bool quiet)
{
    bsp_esp32_set_baud(CHIP_LINK_BAUD_BOOT);
    rx_reset();
    uint32_t version, baud;
    if (!ping(&version, &baud)) {
        if (!quiet) {
            ESP_LOGW(TAG, "no answer at %u baud (factory ESP32 firmware, or a link problem): retrying every %d s",
                     (unsigned)CHIP_LINK_BAUD_BOOT, RETRY_MS / 1000);
        }
        return false;
    }
    if (version != CHIP_LINK_VERSION) {
        ESP_LOGE(TAG, "ESP32 speaks link version %u, we need %d: flash it (./flash-esp32)", (unsigned)version,
                 CHIP_LINK_VERSION);
        return false;
    }
    if (!set_rate(CHIP_LINK_BAUD_RUN)) {
        ESP_LOGW(TAG, "rate change to %u failed", (unsigned)CHIP_LINK_BAUD_RUN);
        return false;   // the ESP32 falls back to the boot rate by itself
    }
    uint32_t ok = echo_check();
    bsp_esp32_stats_t s = bsp_esp32_stats();
    ESP_LOGI(TAG, "link up at %u baud: echo %u/%u, bad crc %u, overflows %u, framing errors %u",
             (unsigned)CHIP_LINK_BAUD_RUN, (unsigned)ok, ECHO_FRAMES, (unsigned)s_rx.bad_crc, (unsigned)s.overflows,
             (unsigned)s.errors);
    return ok == ECHO_FRAMES;
}

static const char *speaker_name(uint32_t s)
{
    return s == CHIP_LINK_SPEAKER_STREAMING ? "streaming" : s == CHIP_LINK_SPEAKER_CONNECTED ? "connected" : "none";
}

static void on_status(const chip_link_status_t *st)
{
    taskENTER_CRITICAL(&s_lock);
    uint32_t before = s_st.speaker;
    s_underruns += st->underruns >= s_underruns_last ? st->underruns - s_underruns_last : st->underruns;
    s_underruns_last = st->underruns;
    s_st = *st;
    s_st_us = esp_timer_get_time();
    taskEXIT_CRITICAL(&s_lock);
    xSemaphoreGive(s_status_sem);
    if (st->speaker != before) {
        ESP_LOGI(TAG, "speaker: %s", speaker_name(st->speaker));
    }
}

static void on_device(const link_frame_t *f)
{
    chip_link_device_t d;
    if (!chip_link_device_unpack(f->payload, f->len, &d)) {
        return;
    }
    taskENTER_CRITICAL(&s_lock);
    if (f->type == 'i') {
        s_spk.current = d;
        s_spk.have_current = true;
    } else if (s_spk.found_n < CHIP_LINK_SCAN_MAX) {
        s_spk.found[s_spk.found_n++] = d;
    }
    taskEXIT_CRITICAL(&s_lock);
    if (f->type == 'i') {
        ESP_LOGI(TAG, "speaker chosen: \"%s\"", d.name);
    } else {
        ESP_LOGI(TAG, "scan: \"%s\" (rssi %d)", d.name, d.rssi);
    }
}

// Sends what the speaker page asked for (from this task: see the top of the file).
static void send_requests(void)
{
    taskENTER_CRITICAL(&s_lock);
    int on = s_spk.req_on;
    bool scan = s_spk.req_scan, query = s_spk.req_query, choose = s_spk.req_choose;
    chip_link_device_t pick = s_spk.choose;
    s_spk.req_on = -1;
    s_spk.req_scan = s_spk.req_query = s_spk.req_choose = false;
    taskEXIT_CRITICAL(&s_lock);
    if (on >= 0) {
        send_u32('O', (uint32_t)on);
    }
    if (scan) {
        send('S', NULL, 0);
    }
    if (choose) {
        uint8_t p[7 + CHIP_LINK_NAME_MAX];
        send('C', p, (uint32_t)chip_link_device_pack(&pick, p));
    }
    if (query) {
        send('Q', NULL, 0);
    }
}

// Reads frames until the link goes quiet.
static void run(void)
{
    int64_t last_rx = esp_timer_get_time(), last_ping = 0;
    send('Q', NULL, 0);   // which speaker is chosen
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (now - last_ping >= (int64_t)CHIP_LINK_KEEPALIVE_MS * 1000) {
            send('P', NULL, 0);
            last_ping = now;
        }
        send_requests();
        link_frame_t f;
        if (wait_frame(&f, CHIP_LINK_STATUS_MS)) {
            last_rx = esp_timer_get_time();
            chip_link_status_t st;
            if (f.type == 's' && chip_link_status_unpack(f.payload, f.len, &st)) {
                on_status(&st);
            } else if (f.type == 'i' || f.type == 'd') {
                on_device(&f);
            } else if (f.type == 'k') {
                chip_link_device_t known[CHIP_LINK_KNOWN_MAX];
                uint32_t n = chip_link_known_unpack(f.payload, f.len, known, CHIP_LINK_KNOWN_MAX);
                taskENTER_CRITICAL(&s_lock);
                memcpy(s_spk.known, known, sizeof known);
                s_spk.known_n = n;
                taskEXIT_CRITICAL(&s_lock);
            } else if (f.type == 'n') {
                taskENTER_CRITICAL(&s_lock);
                s_spk.scan_done = true;
                taskEXIT_CRITICAL(&s_lock);
                ESP_LOGI(TAG, "scan done: %u found", (unsigned)(f.len >= 4 ? link_get_u32(f.payload) : 0));
            }
        } else if (esp_timer_get_time() - last_rx > (int64_t)LINK_LOST_MS * 1000) {
            return;
        }
    }
}

static void link_task(void *arg)
{
    (void)arg;
    if (bsp_esp32_start(CHIP_LINK_BAUD_BOOT) != ESP_OK) {
        ESP_LOGE(TAG, "UART not started: no Bluetooth speaker output");
        vTaskDelete(NULL);
    }
    bool quiet = false;
    for (;;) {
        if (!connect(quiet)) {
            quiet = true;
            vTaskDelay(pdMS_TO_TICKS(RETRY_MS));
            continue;
        }
        taskENTER_CRITICAL(&s_lock);
        s_up = true;
        taskEXIT_CRITICAL(&s_lock);
        run();
        taskENTER_CRITICAL(&s_lock);
        s_up = false;
        s_st.speaker = CHIP_LINK_SPEAKER_NONE;
        taskEXIT_CRITICAL(&s_lock);
        ESP_LOGW(TAG, "link lost (nothing from the ESP32 for %d ms): reconnecting", LINK_LOST_MS);
        quiet = false;
    }
}

void esp32_link_start(void)
{
    s_status_sem = xSemaphoreCreateBinary();
    xTaskCreate(link_task, "esp32", TASK_STACK, NULL, TASK_PRIO, NULL);
}

// ---- audio (player task) --------------------------------------------------------------------------------------
static bool fresh_status(chip_link_status_t *st)
{
    taskENTER_CRITICAL(&s_lock);
    *st = s_st;
    bool ok = s_up && esp_timer_get_time() - s_st_us < (int64_t)STATUS_MAX_MS * 1000;
    taskEXIT_CRITICAL(&s_lock);
    return ok;
}

bool esp32_link_speaker_ready(void)
{
    chip_link_status_t st;
    return fresh_status(&st) && st.speaker == CHIP_LINK_SPEAKER_STREAMING;
}

static bool send_audio(uint8_t type, const void *payload, uint32_t len)
{
    size_t n = link_encode(type, payload, len, s_audio_frame, sizeof s_audio_frame);
    return n && bsp_esp32_write(s_audio_frame, n);
}

bool esp32_link_audio_write(const int16_t *pcm, uint32_t n, uint16_t gain_q15)
{
    int64_t stalled_since = 0;
    while (n) {
        chip_link_status_t st;
        if (!fresh_status(&st) || st.speaker != CHIP_LINK_SPEAKER_STREAMING) {
            return false;
        }
        uint32_t room = chip_link_audio_room(s_sent, st.read_index, CHIP_LINK_AUDIO_TARGET);
        uint32_t k = n < CHIP_LINK_AUDIO_MAX_SAMPLES ? n : CHIP_LINK_AUDIO_MAX_SAMPLES;
        if (k > room) {
            k = room;
        }
        if (k == 0) {
            int64_t now = esp_timer_get_time();
            if (!stalled_since) {
                stalled_since = now;
            } else if (now - stalled_since > (int64_t)STALL_MS * 1000) {
                ESP_LOGW(TAG, "speaker took no audio for %d ms (buffer %u, read %u, sent %u)", STALL_MS,
                         (unsigned)st.buffered, (unsigned)st.read_index, (unsigned)s_sent);
                return false;
            }
            xSemaphoreTake(s_status_sem, pdMS_TO_TICKS(2 * CHIP_LINK_STATUS_MS));
            continue;
        }
        stalled_since = 0;
        link_put_u32(s_audio_payload, s_sent);
        for (uint32_t i = 0; i < k; i++) {
            int16_t v = (int16_t)(((int32_t)pcm[i] * gain_q15) >> 15);   // as bsp_audio_write_mono
            s_audio_payload[4 + 2 * i] = (uint8_t)v;
            s_audio_payload[5 + 2 * i] = (uint8_t)((uint16_t)v >> 8);
        }
        if (!send_audio('A', s_audio_payload, 4 + 2 * k)) {
            return false;
        }
        s_sent += k;
        pcm += k;
        n -= k;
    }
    return true;
}

uint32_t esp32_link_unplayed(void)
{
    chip_link_status_t st;
    int32_t unplayed = fresh_status(&st) ? (int32_t)(s_sent - st.read_index) : 0;
    return unplayed > 0 ? (uint32_t)unplayed : 0;
}

uint32_t esp32_link_audio_flush(void)
{
    uint32_t unplayed = esp32_link_unplayed();
    uint8_t p[4];
    link_put_u32(p, s_sent);
    send_audio('F', p, 4);
    return unplayed;
}

void esp32_link_audio_drain(void)
{
    send_audio('D', NULL, 0);
}

uint32_t esp32_link_underruns(void)
{
    taskENTER_CRITICAL(&s_lock);
    uint32_t n = s_underruns;
    taskEXIT_CRITICAL(&s_lock);
    return n;
}

// ---- speaker page (UI task) -----------------------------------------------------------------------------------
void esp32_link_speaker_info(esp32_speaker_info_t *out)
{
    taskENTER_CRITICAL(&s_lock);
    out->link_up = s_up && esp_timer_get_time() - s_st_us < (int64_t)STATUS_MAX_MS * 1000;
    out->flags = s_st.flags;
    out->speaker = s_st.speaker;
    out->have_current = s_spk.have_current;
    out->current = s_spk.current;
    taskEXIT_CRITICAL(&s_lock);
}

void esp32_link_speaker_set_on(bool on)
{
    taskENTER_CRITICAL(&s_lock);
    s_spk.req_on = on;
    taskEXIT_CRITICAL(&s_lock);
}

void esp32_link_scan(void)
{
    taskENTER_CRITICAL(&s_lock);
    s_spk.found_n = 0;
    s_spk.scan_done = false;
    s_spk.req_scan = true;
    taskEXIT_CRITICAL(&s_lock);
}

uint32_t esp32_link_scan_results(chip_link_device_t *out, uint32_t max, bool *done)
{
    taskENTER_CRITICAL(&s_lock);
    uint32_t n = s_spk.found_n < max ? s_spk.found_n : max;
    for (uint32_t i = 0; i < n; i++) {
        out[i] = s_spk.found[i];
    }
    *done = s_spk.scan_done;
    taskEXIT_CRITICAL(&s_lock);
    return n;
}

uint32_t esp32_link_known(chip_link_device_t *out)
{
    taskENTER_CRITICAL(&s_lock);
    memcpy(out, s_spk.known, sizeof s_spk.known);
    uint32_t n = s_spk.known_n;
    taskEXIT_CRITICAL(&s_lock);
    return n;
}

void esp32_link_choose(const chip_link_device_t *d)
{
    taskENTER_CRITICAL(&s_lock);
    s_spk.choose = *d;
    s_spk.req_choose = true;
    taskEXIT_CRITICAL(&s_lock);
}
