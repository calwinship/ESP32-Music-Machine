// UART link to the ESP32-U4WDH (UART1; pins in board_pins.h). Byte transport only: framing is logic/link.h.
// No flow-control lines exist, so bytes are lost if this side reads too slowly: the RX FIFO interrupt fires at 64 of
// 128 bytes (about 210 us of headroom at 3 Mbaud instead of 27 us with the default 120), and overflows are counted.
#include "bsp/board_pins.h"
#include "bsp/bsp.h"
#include "driver/uart.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

static const char *TAG = "bsp_esp32";

#define PORT       UART_NUM_1
#define RX_BUF     8192
#define TX_BUF     4096
#define EVENTS     32

static QueueHandle_t s_events;
static bsp_esp32_stats_t s_stats;

esp_err_t bsp_esp32_start(uint32_t baud)
{
    const uart_config_t cfg = {
        .baud_rate = (int)baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_driver_install(PORT, RX_BUF, TX_BUF, EVENTS, &s_events, 0), TAG, "driver install");
    ESP_RETURN_ON_ERROR(uart_param_config(PORT, &cfg), TAG, "config");
    ESP_RETURN_ON_ERROR(uart_set_pin(PORT, BSP_ESP32_PIN_TX, BSP_ESP32_PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE),
                        TAG, "pins");
    ESP_RETURN_ON_ERROR(uart_set_rx_full_threshold(PORT, 64), TAG, "rx threshold");
    s_stats = (bsp_esp32_stats_t){0};
    return ESP_OK;
}

esp_err_t bsp_esp32_set_baud(uint32_t baud)
{
    uart_wait_tx_done(PORT, pdMS_TO_TICKS(200));
    ESP_RETURN_ON_ERROR(uart_set_baudrate(PORT, baud), TAG, "baud");
    uart_flush_input(PORT);
    xQueueReset(s_events);
    s_stats = (bsp_esp32_stats_t){0};
    return ESP_OK;
}

// Counts error events; the driver itself already dropped the damaged bytes / reset the FIFO.
static void drain_events(void)
{
    uart_event_t ev;
    while (xQueueReceive(s_events, &ev, 0) == pdTRUE) {
        if (ev.type == UART_FIFO_OVF || ev.type == UART_BUFFER_FULL) {
            s_stats.overflows++;
            if (ev.type == UART_BUFFER_FULL) {
                uart_flush_input(PORT);   // as the IDF uart_events example: otherwise RX stays blocked
            }
        } else if (ev.type == UART_FRAME_ERR || ev.type == UART_PARITY_ERR) {
            s_stats.errors++;
        }
    }
}

// uart_read_bytes waits until it has all len bytes, so ask only for what is buffered: wait for the first byte, then
// take whatever else has arrived. (Asking for len made every frame's tail wait out the whole timeout.)
int bsp_esp32_read(void *buf, size_t len, int timeout_ms)
{
    drain_events();
    if (len == 0) {
        return 0;
    }
    uint8_t *p = buf;
    int n = uart_read_bytes(PORT, p, 1, pdMS_TO_TICKS(timeout_ms));
    if (n <= 0) {
        return 0;
    }
    size_t avail = 0;
    uart_get_buffered_data_len(PORT, &avail);
    if (avail > len - 1) {
        avail = len - 1;
    }
    int more = avail ? uart_read_bytes(PORT, p + 1, avail, 0) : 0;
    return 1 + (more > 0 ? more : 0);
}

bool bsp_esp32_write(const void *buf, size_t len)
{
    return uart_write_bytes(PORT, buf, len) == (int)len;
}

void bsp_esp32_wait_tx(int timeout_ms)
{
    uart_wait_tx_done(PORT, pdMS_TO_TICKS(timeout_ms));
}

void bsp_esp32_flush_rx(void)
{
    uart_flush_input(PORT);
}

bsp_esp32_stats_t bsp_esp32_stats(void)
{
    drain_events();
    return s_stats;
}
