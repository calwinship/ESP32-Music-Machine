// UART link to the ESP32-U4WDH (protocol: logic/chip_link.h). Step 1 of the Bluetooth speaker work: a one-off test
// at boot that proves the link and finds a baud rate that works. It pings the ESP32 at the boot rate; if that
// answers, it echoes TEST_FRAMES test frames at each rate in RATES and logs the error counts from both sides, then
// goes back to the boot rate. It runs in its own task and does not touch the player.
#include <string.h>

#include "bsp/bsp.h"
#include "esp32_link.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "logic/chip_link.h"
#include "logic/link.h"

static const char *TAG = "esp32";

#define TASK_STACK    4096
#define TASK_PRIO     3
#define START_DELAY   3000      // ms after boot, so the boot log comes first
#define REPLY_MS      300
#define ECHO_MS       100
#define TEST_FRAMES   500
#define TEST_SIZE     1024      // payload bytes per echo frame (0.5 MB each way per rate)

static const uint32_t RATES[] = {1000000, 2000000, 3000000};

static uint8_t s_rxbuf[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD];
static uint8_t s_txbuf[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD];
static uint8_t s_payload[CHIP_LINK_MAX_PAYLOAD];
static uint8_t s_in[256];
static size_t s_in_n, s_in_off;   // bytes read but not yet fed to s_rx
static link_rx_t s_rx;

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

// Waits for a frame of this type (others are skipped).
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

static bool ping(uint32_t *version, uint32_t *uptime_ms, uint32_t *baud)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        link_frame_t f;
        if (send('P', NULL, 0) && wait_type('p', &f, REPLY_MS) && f.len >= 12) {
            *version = link_get_u32(f.payload);
            *uptime_ms = link_get_u32(f.payload + 4);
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
        ESP_LOGW(TAG, "no reply to rate change to %u", (unsigned)baud);
        return false;
    }
    bsp_esp32_set_baud(baud);
    rx_reset();
    vTaskDelay(pdMS_TO_TICKS(20));   // the ESP32 switches right after sending 'r'
    uint32_t v, up, b;
    return ping(&v, &up, &b) && b == baud;
}

// After a failed rate: the ESP32 falls back to the boot rate by itself (CHIP_LINK_FALLBACK_MS).
static bool recover(void)
{
    bsp_esp32_set_baud(CHIP_LINK_BAUD_BOOT);
    rx_reset();
    vTaskDelay(pdMS_TO_TICKS(CHIP_LINK_FALLBACK_MS + 500));
    uint32_t v, up, b;
    bool ok = ping(&v, &up, &b);
    ESP_LOGI(TAG, "back at %u baud: %s", (unsigned)CHIP_LINK_BAUD_BOOT, ok ? "ESP32 answers" : "ESP32 does not answer");
    return ok;
}

static void echo_test(uint32_t baud)
{
    uint32_t ok = 0, bad = 0, lost = 0, late = 0;
    int64_t t0 = esp_timer_get_time();
    for (uint32_t seq = 0; seq < TEST_FRAMES; seq++) {
        chip_link_pattern(seq, s_payload, TEST_SIZE);
        if (!send('E', s_payload, TEST_SIZE)) {
            lost++;
            continue;
        }
        for (;;) {
            link_frame_t f;
            if (!wait_frame(&f, ECHO_MS)) {
                lost++;
                break;
            }
            uint32_t got;
            bool pattern = f.type == 'e' && f.len == TEST_SIZE && chip_link_pattern_ok(f.payload, f.len, &got);
            if (pattern && got == seq) {
                ok++;
                break;
            }
            if (pattern && got < seq) {   // echo of a frame we already gave up on: keep waiting for this one
                late++;
                continue;
            }
            bad++;
            break;
        }
    }
    int64_t us = esp_timer_get_time() - t0;
    bsp_esp32_stats_t s3 = bsp_esp32_stats();
    link_frame_t f;
    uint32_t e[6] = {0};
    bool have_e = send('T', NULL, 0) && wait_type('t', &f, REPLY_MS) && f.len >= 24;
    for (int i = 0; have_e && i < 6; i++) {
        e[i] = link_get_u32(f.payload + 4 * i);
    }
    ESP_LOGI(TAG, "%u baud: %u/%u echoes ok, %u bad, %u lost, %u late; %u KB/s each way", (unsigned)baud,
             (unsigned)ok, (unsigned)TEST_FRAMES, (unsigned)bad, (unsigned)lost, (unsigned)late,
             (unsigned)((uint64_t)ok * TEST_SIZE * 1000 / (us ? us : 1)));
    ESP_LOGI(TAG, "  S3 rx: bad crc %u, skipped %u, overflows %u, framing errors %u", (unsigned)s_rx.bad_crc,
             (unsigned)s_rx.skipped, (unsigned)s3.overflows, (unsigned)s3.errors);
    if (have_e) {
        ESP_LOGI(TAG, "  ESP32 rx: good %u, bad crc %u, skipped %u, overflows %u, framing errors %u", (unsigned)e[0],
                 (unsigned)e[1], (unsigned)e[2], (unsigned)e[3], (unsigned)e[4]);
    } else {
        ESP_LOGW(TAG, "  ESP32 stats: no reply");
    }
}

static void test_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(START_DELAY));
    if (bsp_esp32_start(CHIP_LINK_BAUD_BOOT) != ESP_OK) {
        ESP_LOGE(TAG, "UART not started");
        vTaskDelete(NULL);
    }
    rx_reset();
    uint32_t version, uptime, baud;
    if (!ping(&version, &uptime, &baud)) {
        ESP_LOGW(TAG, "no answer at %u baud (factory ESP32 firmware, or a link problem): link test skipped",
                 (unsigned)CHIP_LINK_BAUD_BOOT);
        vTaskDelete(NULL);
    }
    ESP_LOGI(TAG, "ESP32 answers: link version %u, up %u ms, %u baud", (unsigned)version, (unsigned)uptime,
             (unsigned)baud);
    for (size_t i = 0; i < sizeof RATES / sizeof RATES[0]; i++) {
        if (!set_rate(RATES[i])) {
            ESP_LOGW(TAG, "%u baud: link lost after the switch", (unsigned)RATES[i]);
            if (!recover()) {
                break;
            }
            continue;
        }
        echo_test(RATES[i]);
    }
    if (!set_rate(CHIP_LINK_BAUD_BOOT)) {
        recover();
    }
    ESP_LOGI(TAG, "link test done");
    vTaskDelete(NULL);
}

void esp32_link_start(void)
{
    xTaskCreate(test_task, "esp32", TASK_STACK, NULL, TASK_PRIO, NULL);
}
