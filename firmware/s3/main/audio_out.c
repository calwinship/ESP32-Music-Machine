#include "audio_out.h"

#include "bsp/bsp.h"
#include "esp32_link.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "logic/chip_link.h"

static const char *TAG = "output";

#define SPEAKER_RETRY_MS 2000   // after the speaker stopped taking audio, stay on the jack at least this long

static uint32_t s_rate;
static bool s_speaker;
static int64_t s_no_speaker_until;

bool audio_out_init(uint32_t sample_rate)
{
    s_rate = sample_rate;
    if (s_rate != CHIP_LINK_AUDIO_RATE) {
        ESP_LOGI(TAG, "tunes at %u Hz: jack only (the Bluetooth speaker needs %u Hz)", (unsigned)s_rate,
                 (unsigned)CHIP_LINK_AUDIO_RATE);
    }
    return bsp_audio_init(sample_rate) == ESP_OK && bsp_audio_start() == ESP_OK;
}

static void to_jack(const char *why)
{
    s_speaker = false;
    bsp_audio_start();
    ESP_LOGI(TAG, "jack (%s)", why);
}

// Follows the speaker: on it when it streams, back to the jack when it goes.
static void choose(void)
{
    bool want = s_rate == CHIP_LINK_AUDIO_RATE && esp_timer_get_time() >= s_no_speaker_until &&
                esp32_link_speaker_ready();
    if (want == s_speaker) {
        return;
    }
    if (want) {
        bsp_audio_stop();
        esp32_link_audio_flush();   // start the speaker buffer clean, numbered from what we send next
        s_speaker = true;
        ESP_LOGI(TAG, "Bluetooth speaker");
    } else {
        to_jack("speaker gone");
    }
}

bool audio_out_write(const int16_t *pcm, uint32_t n)
{
    choose();
    if (s_speaker) {
        if (esp32_link_audio_write(pcm, n, bsp_audio_gain_q15())) {
            return true;
        }
        s_no_speaker_until = esp_timer_get_time() + (int64_t)SPEAKER_RETRY_MS * 1000;
        to_jack("speaker stopped taking audio");
    }
    return bsp_audio_write_mono(pcm, n) == ESP_OK;
}

void audio_out_silence(uint32_t n)
{
    choose();
    if (s_speaker) {
        uint32_t ms = n * 1000u / s_rate;
        vTaskDelay(pdMS_TO_TICKS(ms ? ms : 1));
        return;
    }
    bsp_audio_write_silence(n);
}

bool audio_out_on_speaker(void)
{
    return s_speaker;
}

uint32_t audio_out_cut(void)
{
    return s_speaker ? esp32_link_audio_flush() : 0;
}

void audio_out_drain(void)
{
    if (s_speaker) {
        esp32_link_audio_drain();
    }
}

uint32_t audio_out_unplayed(void)
{
    return s_speaker ? esp32_link_unplayed() : 0;
}

uint32_t audio_out_underruns(void)
{
    return bsp_audio_underruns() + esp32_link_underruns();
}
