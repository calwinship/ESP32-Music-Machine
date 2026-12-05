// ESP32-U4WDH firmware: Bluetooth speaker output for the S3's tune player (work in progress).
// - Un-mutes the DAC (XSMT high) first thing; the S3's jack audio depends on it.
// - UART link to the S3 (link.c, logic/chip_link.h).
// - Bluetooth A2DP source (bt_source.c) to the speaker chosen on the S3, playing the audio the S3 sends.
// Logs: UART0 (CH340, plug flipped) at 115200: ./logs <s> -p <port> --allow-non-espressif --reset classic.
// Factory firmware backup and restore: docs/backups.md.
#include "bt_source.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_system.h"
#include "link.h"
#include "nvs_flash.h"
#include "pins.h"

static const char *TAG = "app";

static void dac_unmute(void)
{
    gpio_set_level(PIN_DAC_XSMT, 1);   // level first, so the pin is high the moment it becomes an output
    const gpio_config_t io = {.pin_bit_mask = 1ULL << PIN_DAC_XSMT, .mode = GPIO_MODE_OUTPUT};
    ESP_ERROR_CHECK(gpio_config(&io));
    gpio_set_level(PIN_DAC_XSMT, 1);
}

#if KNOB_SLEEP_TEST
// ---- light-sleep de-risk test (./flash-esp32 --sleep-test --yes; docs/plan-backlog.md §6) ----------------------
// Not the product: no Bluetooth, no link protocol. Questions it answers on this board:
//   1. does the S3's UART line (IO18, idle high) wake the ESP32 from light sleep (GPIO wake on a low level)?
//   2. does the jack stay un-muted while the ESP32 sleeps (XSMT on IO32 held high with gpio_hold_en)?
//   3. what arrives after a wake: is the first frame complete, or are its first bytes lost?
// The S3 (normal firmware) gets no answer from this test, so it pings at 115200 every 2 s: those pings wake us.
// Play a tune on the jack while this runs and listen. Logs: UART0 (CH340) as usual.
#define TEST_UART     UART_NUM_1
#define TEST_BAUD     115200     // CHIP_LINK_BAUD_BOOT: what the S3 pings at while it looks for the ESP32
#define LISTEN_MS     150        // awake this long after a wake, collecting what arrives
#define FALLBACK_S    30         // timer wake if nothing comes

static void sleep_test(void)
{
    const uart_config_t cfg = {.baud_rate = TEST_BAUD, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
                               .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
                               .source_clk = UART_SCLK_DEFAULT};
    ESP_ERROR_CHECK(uart_driver_install(TEST_UART, 1024, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(TEST_UART, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(TEST_UART, PIN_S3_TX, PIN_S3_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(gpio_hold_en(PIN_DAC_XSMT));   // keep XSMT high through sleep (IO32 is an RTC pin)
    ESP_ERROR_CHECK(gpio_wakeup_enable(PIN_S3_RX, GPIO_INTR_LOW_LEVEL));
    ESP_ERROR_CHECK(esp_sleep_enable_gpio_wakeup());
    ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup((uint64_t)FALLBACK_S * 1000000u));
    ESP_LOGI(TAG, "sleep test: XSMT held high; sleeping until the S3's line (IO18) or %d s", FALLBACK_S);
    uint8_t buf[64];
    for (unsigned cycle = 1;; cycle++) {
        vTaskDelay(pdMS_TO_TICKS(20));
        uart_flush_input(TEST_UART);
        uart_wait_tx_idle_polling(CONFIG_ESP_CONSOLE_UART_NUM);   // let the log out before the clocks stop
        int64_t t0 = esp_timer_get_time();
        esp_err_t err = esp_light_sleep_start();
        int64_t slept = esp_timer_get_time() - t0;
        esp_sleep_wakeup_cause_t why = esp_sleep_get_wakeup_cause();
        int n = uart_read_bytes(TEST_UART, buf, sizeof buf, pdMS_TO_TICKS(LISTEN_MS));
        int kl = -1;   // where the first 'K' 'L' frame start is in what arrived (0 = nothing lost)
        for (int i = 0; n > 1 && i + 1 < n; i++) {
            if (buf[i] == 'K' && buf[i + 1] == 'L') {
                kl = i;
                break;
            }
        }
        ESP_LOGI(TAG, "wake %u: %s after %lld ms asleep (%s); %d byte(s) in %d ms, first frame start at %d, XSMT %d",
                 cycle, why == ESP_SLEEP_WAKEUP_GPIO ? "GPIO (S3 line)" : why == ESP_SLEEP_WAKEUP_TIMER ? "timer" : "other",
                 (long long)(slept / 1000), esp_err_to_name(err), n, LISTEN_MS, kl, gpio_get_level(PIN_DAC_XSMT));
        if (n > 0) {
            ESP_LOG_BUFFER_HEX(TAG, buf, n > 16 ? 16 : n);
        }
    }
}
#endif

void app_main(void)
{
    dac_unmute();
#if KNOB_SLEEP_TEST
    sleep_test();   // never returns
#endif
    ESP_LOGI(TAG, "DAC un-muted (IO32 high)");
    link_start();

    // Bluetooth keeps pairing keys and radio calibration in NVS. The NVS partition (0x9000) still holds the factory
    // firmware's data. If it cannot be opened we do NOT erase it here (project rule: ask first); Bluetooth stays off.
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed (%s): Bluetooth not started. Erasing NVS would fix it: ask the user first",
                 esp_err_to_name(err));
        return;
    }
    err = bt_source_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Bluetooth not started: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "free heap %u bytes (smallest so far %u)", (unsigned)esp_get_free_heap_size(),
             (unsigned)esp_get_minimum_free_heap_size());
}
