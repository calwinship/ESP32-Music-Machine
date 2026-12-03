// UART link to the S3 (logic/chip_link.h): ping, echo, baud change, stats; audio ('A', 'F', 'D') into the Bluetooth
// buffer (bt_source.c); speaker commands ('O', 'S', 'C', 'Q') to bt_source ('Q': 'i' + 'k' back); a status frame every CHIP_LINK_STATUS_MS.
// Frames are sent by this task and by the bt task (scan results, speaker info): send() holds s_tx_lock. Falls back to the boot rate after
// CHIP_LINK_FALLBACK_MS without a good frame at another rate. Runs in its own task.
#include <string.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "logic/chip_link.h"
#include "logic/link.h"
#include "bt_source.h"
#include "link.h"
#include "pins.h"

static const char *TAG = "link";

#define PORT     UART_NUM_1
#define RX_BUF   8192
#define TX_BUF   4096
#define EVENTS   32

static QueueHandle_t s_events;
static uint32_t s_baud = CHIP_LINK_BAUD_BOOT;
static uint32_t s_good, s_overflows, s_errors;
static uint8_t s_rxbuf[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD];
static uint8_t s_txbuf[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD];
static SemaphoreHandle_t s_tx_lock;
static link_rx_t s_rx;

static void uart_start(void)
{
    const uart_config_t cfg = {
        .baud_rate = CHIP_LINK_BAUD_BOOT,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(PORT, RX_BUF, TX_BUF, EVENTS, &s_events, 0));
    ESP_ERROR_CHECK(uart_param_config(PORT, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(PORT, PIN_S3_TX, PIN_S3_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    // RX interrupt at 64 of 128 FIFO bytes: ~210 us of headroom at 3 Mbaud (default 120 leaves ~27 us).
    ESP_ERROR_CHECK(uart_set_rx_full_threshold(PORT, 64));
}

static void reset_counters(void)
{
    link_rx_init(&s_rx, s_rxbuf, sizeof s_rxbuf);
    s_good = s_overflows = s_errors = 0;
    xQueueReset(s_events);
}

static void set_baud(uint32_t baud)
{
    uart_wait_tx_done(PORT, pdMS_TO_TICKS(200));
    uart_set_baudrate(PORT, baud);
    uart_flush_input(PORT);
    s_baud = baud;
    reset_counters();
}

static void drain_events(void)
{
    uart_event_t ev;
    while (xQueueReceive(s_events, &ev, 0) == pdTRUE) {
        if (ev.type == UART_FIFO_OVF || ev.type == UART_BUFFER_FULL) {
            s_overflows++;
            if (ev.type == UART_BUFFER_FULL) {
                uart_flush_input(PORT);
            }
        } else if (ev.type == UART_FRAME_ERR || ev.type == UART_PARITY_ERR) {
            s_errors++;
        }
    }
}

// Wait for the first byte, then take whatever else is buffered (uart_read_bytes waits for all len bytes otherwise).
static int read_some(uint8_t *buf, size_t len, int timeout_ms)
{
    int n = uart_read_bytes(PORT, buf, 1, pdMS_TO_TICKS(timeout_ms));
    if (n <= 0) {
        return 0;
    }
    size_t avail = 0;
    uart_get_buffered_data_len(PORT, &avail);
    if (avail > len - 1) {
        avail = len - 1;
    }
    int more = avail ? uart_read_bytes(PORT, buf + 1, avail, 0) : 0;
    return 1 + (more > 0 ? more : 0);
}

static void send(uint8_t type, const void *payload, uint32_t len)
{
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    size_t n = link_encode(type, payload, len, s_txbuf, sizeof s_txbuf);
    if (n) {
        uart_write_bytes(PORT, s_txbuf, n);
    }
    xSemaphoreGive(s_tx_lock);
}

void link_send_device(uint8_t type, const chip_link_device_t *d)
{
    uint8_t p[7 + CHIP_LINK_NAME_MAX];
    send(type, p, (uint32_t)chip_link_device_pack(d, p));
}

void link_send_info(void)
{
    chip_link_device_t d;
    bt_info(&d);
    link_send_device('i', &d);
    chip_link_device_t known[CHIP_LINK_KNOWN_MAX];
    uint32_t n = bt_known(known);
    uint8_t p[CHIP_LINK_KNOWN_BYTES];
    send('k', p, (uint32_t)chip_link_known_pack(known, n, p));
}

void link_send_scan_done(uint32_t count)
{
    uint8_t p[4];
    link_put_u32(p, count);
    send('n', p, 4);
}

static void send_words(uint8_t type, const uint32_t *w, size_t count)
{
    uint8_t p[32];
    for (size_t i = 0; i < count; i++) {
        link_put_u32(p + 4 * i, w[i]);
    }
    send(type, p, (uint32_t)(4 * count));
}

static void handle(const link_frame_t *f)
{
    switch (f->type) {
    case 'P': {
        uint32_t w[3] = {CHIP_LINK_VERSION, (uint32_t)(esp_timer_get_time() / 1000), s_baud};
        send_words('p', w, 3);
        break;
    }
    case 'E':
        send('e', f->payload, f->len);
        break;
    case 'A':
        if (f->len >= 4) {
            static int16_t pcm[CHIP_LINK_AUDIO_MAX_SAMPLES];   // payload is not 2-byte aligned: copy out
            uint32_t n = (f->len - 4) / 2;
            memcpy(pcm, f->payload + 4, n * 2);
            bt_audio_write(link_get_u32(f->payload), pcm, n);
        }
        break;
    case 'F':
        if (f->len >= 4) {
            bt_audio_flush(link_get_u32(f->payload));
        }
        break;
    case 'D':
        bt_audio_drain();
        break;
    case 'O':
        if (f->len >= 4) {
            bt_cmd_on(link_get_u32(f->payload) != 0);
        }
        break;
    case 'S':
        bt_cmd_scan();
        break;
    case 'C': {
        chip_link_device_t d = {0};
        if (chip_link_device_unpack(f->payload, f->len, &d)) {
            bt_cmd_choose(&d);
        }
        break;
    }
    case 'Q':
        link_send_info();
        break;
    case 'R':
        if (f->len >= 4) {
            uint32_t baud = link_get_u32(f->payload);
            send_words('r', &baud, 1);
            set_baud(baud);
            ESP_LOGI(TAG, "baud %u", (unsigned)baud);
        }
        break;
    case 'T': {
        drain_events();
        uint32_t w[6] = {s_good, s_rx.bad_crc, s_rx.skipped, s_overflows, s_errors, s_baud};
        send_words('t', w, 6);
        ESP_LOGI(TAG, "stats at %u baud: good %u, bad crc %u, skipped %u, overflows %u, framing errors %u",
                 (unsigned)s_baud, (unsigned)s_good, (unsigned)s_rx.bad_crc, (unsigned)s_rx.skipped,
                 (unsigned)s_overflows, (unsigned)s_errors);
        break;
    }
    default:
        break;
    }
}

static void send_status(void)
{
    chip_link_status_t st;
    uint8_t p[CHIP_LINK_STATUS_BYTES];
    bt_status(&st);
    chip_link_status_pack(&st, p);
    send('s', p, sizeof p);
}

static void link_task(void *arg)
{
    (void)arg;
    static uint8_t in[256];
    int64_t last_good_us = esp_timer_get_time(), last_status_us = 0;
    for (;;) {
        drain_events();
        int64_t now = esp_timer_get_time();
        if (now - last_status_us >= (int64_t)CHIP_LINK_STATUS_MS * 1000) {
            send_status();
            last_status_us = now;
        }
        int n = read_some(in, sizeof in, 5);
        size_t off = 0;
        while (n > 0 && off < (size_t)n) {
            size_t used;
            link_frame_t f;
            bool got = link_rx_feed(&s_rx, in + off, (size_t)n - off, &used, &f);
            off += used;
            if (got) {
                s_good++;
                last_good_us = esp_timer_get_time();
                handle(&f);
            }
        }
        if (s_baud != CHIP_LINK_BAUD_BOOT &&
            esp_timer_get_time() - last_good_us > (int64_t)CHIP_LINK_FALLBACK_MS * 1000) {
            ESP_LOGW(TAG, "no good frame for %d ms at %u baud: back to %u", CHIP_LINK_FALLBACK_MS, (unsigned)s_baud,
                     (unsigned)CHIP_LINK_BAUD_BOOT);
            set_baud(CHIP_LINK_BAUD_BOOT);
            last_good_us = esp_timer_get_time();
        }
    }
}

void link_start(void)
{
    s_tx_lock = xSemaphoreCreateMutex();
    uart_start();
    reset_counters();
    ESP_LOGI(TAG, "UART1 TX IO%d RX IO%d at %u baud, version %d", PIN_S3_TX, PIN_S3_RX,
             (unsigned)CHIP_LINK_BAUD_BOOT, CHIP_LINK_VERSION);
    xTaskCreate(link_task, "link", 4096, NULL, 5, NULL);
}
