// Board support: the only code that touches ESP32-S3 peripherals. Logic lives in components/logic (host-tested).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "bsp/board_pins.h"

#ifdef __cplusplus
extern "C" {
#endif

// Backlight, QSPI panel, I2C + touch, LVGL (v8) port with its own task. Call once.
esp_err_t bsp_display_start(void);

// LVGL is not thread-safe: wrap every LVGL call made outside LVGL callbacks/timers in lock/unlock.
// timeout_ms < 0 waits forever. LVGL timers and event callbacks already run with the lock held.
bool bsp_display_lock(int timeout_ms);
void bsp_display_unlock(void);

// Backlight PWM duty 0 (off) .. 255 (full). bsp_display_start leaves it off.
void bsp_backlight_set(uint8_t duty);
// Ramp the backlight from off to `duty` (255 = full) over about `ms` (non-blocking).
void bsp_backlight_fade_in(uint32_t ms, uint8_t duty);

// Supply voltage on BATT_ADC (the "5V" net), in mV, averaged over a few reads; 0 if the ADC failed.
// bsp_battery_init is called by the first read.
uint32_t bsp_supply_mv(void);

// Start sampling knob #1 every BSP_KNOB_SAMPLE_MS ms.
esp_err_t bsp_knob_start(void);
// Steps since the last call (+ clockwise, - anticlockwise); clears the count. Safe from any task.
int32_t bsp_knob_take_delta(void);

// ---- audio: I2S -> CH445P -> PCM5100A -> 3.5 mm jack. Standard (Philips) I2S, 16-bit stereo, no MCLK. ----------
// Selects the S3 on the DAC switch, configures the channel (left disabled) and self-tests the underrun counter:
// it runs the channel with no data for 300 ms and logs how many underruns that produced (must be > 0).
esp_err_t bsp_audio_init(uint32_t sample_rate);
// Fill the DMA buffers with silence and start the clocks. Write audio right after.
esp_err_t bsp_audio_start(void);
// Stop the clocks (no underruns are counted while stopped).
esp_err_t bsp_audio_stop(void);
// Blocking write of mono samples, sent identically on left and right.
esp_err_t bsp_audio_write_mono(const int16_t *pcm, size_t samples);
esp_err_t bsp_audio_write_silence(size_t samples);
// Output gain, Q15 (32767 = 1.0), applied to every following write. Safe from any task.
void bsp_audio_set_gain_q15(uint16_t gain);
uint16_t bsp_audio_gain_q15(void);
// Times the DMA sent a buffer that had not been refilled (a TX underrun) since bsp_audio_init's self-test.
uint32_t bsp_audio_underruns(void);
// Underruns the self-test produced (0 would mean the counter cannot be trusted).
uint32_t bsp_audio_selftest_underruns(void);

// ---- storage: tunes, read-only FAT at BSP_TUNES_PATH: the SD card if it holds tunes, else the `tunes` partition --
// Tunes are opened by path under this mount point only, so the player does not care which one it is.
#define BSP_TUNES_PATH "/tunes"
typedef enum { BSP_STORAGE_NONE = 0, BSP_STORAGE_FLASH = 1, BSP_STORAGE_SD = 2 } bsp_storage_source_t;
esp_err_t bsp_storage_mount(void);
bsp_storage_source_t bsp_storage_source(void);
// Sectors (512 B) of the SD card seen by bsp_storage_mount, 0 if none answered.
uint32_t bsp_storage_card_sectors(void);
// Bytes the mounted tunes volume uses (its size minus its free space) and the size of what holds it: the SD card, or
// the `tunes` partition. False if nothing is mounted.
bool bsp_storage_usage(uint64_t *used, uint64_t *capacity);

// ---- SD card, raw (sync mode only: never together with bsp_storage_mount) ---------------------------------------
#define BSP_SD_MAX_SECTORS 64
esp_err_t bsp_sd_init(void);
// Card size in 512-byte sectors (from bsp_sd_init, else from bsp_storage_mount); 0 if no card.
uint32_t bsp_sd_sectors(void);
// Writes count (1..BSP_SD_MAX_SECTORS) sectors from a DMA-capable buffer, reads them back and compares.
// ESP_ERR_INVALID_CRC if the read-back differs.
esp_err_t bsp_sd_write_verified(uint32_t first, const void *data, uint32_t count);

// ---- USB link to ./sync-tunes (shares the USB-Serial-JTAG port with the log console) ---------------------------
esp_err_t bsp_link_start(void);
// Bytes read (0 on timeout).
int bsp_link_read(void *buf, size_t len, int timeout_ms);
// Sends buf as one piece (len <= 4 KB); false if it could not be queued within 200 ms.
bool bsp_link_write(const void *buf, size_t len);
void bsp_link_flush(int timeout_ms);

// ---- UART link to the ESP32-U4WDH (UART1, pins in board_pins.h; protocol: logic/chip_link.h) ----------------------
esp_err_t bsp_esp32_start(uint32_t baud);
esp_err_t bsp_esp32_set_baud(uint32_t baud);
// Bytes read (0 on timeout).
int bsp_esp32_read(void *buf, size_t len, int timeout_ms);
// Queues buf for sending; false if it could not be queued within 200 ms.
bool bsp_esp32_write(const void *buf, size_t len);
void bsp_esp32_wait_tx(int timeout_ms);
// Drops received bytes not yet read.
void bsp_esp32_flush_rx(void);
typedef struct {
    uint32_t overflows;   // UART hardware FIFO or driver buffer overflowed (bytes lost)
    uint32_t errors;      // framing / parity errors (signal problems)
} bsp_esp32_stats_t;
// Counters since bsp_esp32_start (or the last bsp_esp32_set_baud).
bsp_esp32_stats_t bsp_esp32_stats(void);

#ifdef __cplusplus
}
#endif
