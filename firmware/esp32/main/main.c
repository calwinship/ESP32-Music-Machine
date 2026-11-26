// ESP32-U4WDH firmware: Bluetooth speaker output for the S3's tune player (work in progress).
// - Un-mutes the DAC (XSMT high) first thing; the S3's jack audio depends on it.
// - UART link to the S3 (link.c, logic/chip_link.h).
// - Bluetooth A2DP source (bt_source.c) to BT_SPEAKER_NAME, playing the audio the S3 sends over the link.
// Logs: UART0 (CH340, plug flipped) at 115200: ./logs <s> -p <port> --allow-non-espressif --reset classic.
// Factory firmware backup and restore: docs/backups.md.
#include "bt_source.h"
#include "driver/gpio.h"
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

void app_main(void)
{
    dac_unmute();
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
