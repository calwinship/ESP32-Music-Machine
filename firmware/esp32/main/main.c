// ESP32-U4WDH firmware, step 1 of the Bluetooth speaker work: the UART link to the S3, nothing else yet.
// - Un-mutes the DAC (XSMT high) first thing; the S3's jack audio depends on it.
// - Answers the S3 (logic/chip_link.h): ping, echo, baud change, stats. Falls back to the boot rate after
//   CHIP_LINK_FALLBACK_MS without a good frame at another rate.
// - Logs to UART0 (CH340, plug flipped) at 115200; read it with ./logs -p <port> --allow-non-espressif.
// Bluetooth is not enabled. Factory firmware backup and restore: docs/backups.md.
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "logic/chip_link.h"
#include "logic/link.h"
#include "pins.h"

static const char *TAG = "esp32";

#define PORT     UART_NUM_1
#define RX_BUF   8192
#define TX_BUF   4096
#define EVENTS   32

static QueueHandle_t s_events;
static uint32_t s_baud = CHIP_LINK_BAUD_BOOT;
static uint32_t s_good, s_overflows, s_errors;
static uint8_t s_rxbuf[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD];
static uint8_t s_txbuf[LINK_OVERHEAD + CHIP_LINK_MAX_PAYLOAD];
static link_rx_t s_rx;

static void dac_unmute(void)
{
    gpio_set_level(PIN_DAC_XSMT, 1);   // level first, so the pin is high the moment it becomes an output
    const gpio_config_t io = {.pin_bit_mask = 1ULL << PIN_DAC_XSMT, .mode = GPIO_MODE_OUTPUT};
    ESP_ERROR_CHECK(gpio_config(&io));
    gpio_set_level(PIN_DAC_XSMT, 1);
}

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
    size_t n = link_encode(type, payload, len, s_txbuf, sizeof s_txbuf);
    if (n) {
        uart_write_bytes(PORT, s_txbuf, n);
    }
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

void app_main(void)
{
    dac_unmute();
    uart_start();
    reset_counters();
    ESP_LOGI(TAG, "DAC un-muted (IO32 high); link on UART1 TX IO%d RX IO%d at %u baud, version %d", PIN_S3_TX,
             PIN_S3_RX, (unsigned)CHIP_LINK_BAUD_BOOT, CHIP_LINK_VERSION);

    static uint8_t in[256];
    int64_t last_good_us = esp_timer_get_time();
    for (;;) {
        drain_events();
        int n = read_some(in, sizeof in, 50);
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
