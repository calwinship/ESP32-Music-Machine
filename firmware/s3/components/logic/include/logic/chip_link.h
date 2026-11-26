// Link between the ESP32-S3 (firmware/s3) and the ESP32-U4WDH (firmware/esp32). Plain C, host-tested
// (tests/host/test_chip_link.c).
//
// Wires (docs/hardware.md "How the two chips are linked"): S3 GPIO38 (TX) -> ESP32 IO18 (RX) and
// ESP32 IO23 (TX) -> S3 GPIO48 (RX), 8N1, no flow-control lines. We write both firmwares, so each wire has exactly one
// driver by construction; the direction matches the net names (ESP32S3_TX / ESP32S3_RX).
//
// Frames are the same as on the USB link (logic/link.h): 'K' 'L' type(u8) len(u32 LE) payload crc(u32 LE).
// Both chips start at CHIP_LINK_BAUD_BOOT. Messages (u32 little-endian):
//   S3 -> ESP32                 ESP32 -> S3
//   'P' ping                    'p' {version, uptime_ms, baud}
//   'E' echo {seq, data...}     'e' the same payload back (test pattern: chip_link_pattern)
//   'R' rate {baud}             'r' {baud}: sent at the old rate, then the ESP32 switches and zeroes its counters
//   'T' stats                   't' {rx_good, rx_bad_crc, rx_skipped, rx_overflows, rx_errors, baud}
// The ESP32 goes back to CHIP_LINK_BAUD_BOOT by itself after CHIP_LINK_FALLBACK_MS without a good frame at any other
// rate, so a rate that does not work never strands the link.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CHIP_LINK_VERSION      1
#define CHIP_LINK_BAUD_BOOT    115200
#define CHIP_LINK_FALLBACK_MS  3000
#define CHIP_LINK_MAX_PAYLOAD  1024   // largest frame either side accepts (receive buffers are sized from this)

// Echo test pattern: payload = seq (u32 LE) followed by n - 4 pseudo-random bytes that depend only on seq (every
// byte value occurs, including the frame magic). n must be >= 4.
void chip_link_pattern(uint32_t seq, uint8_t *payload, size_t n);
// True if payload (n >= 4 bytes) is exactly chip_link_pattern(seq, ..., n) for the seq it starts with; *seq = that seq.
bool chip_link_pattern_ok(const uint8_t *payload, size_t n, uint32_t *seq);

#ifdef __cplusplus
}
#endif
