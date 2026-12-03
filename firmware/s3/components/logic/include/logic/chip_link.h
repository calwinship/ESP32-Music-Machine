// Link between the ESP32-S3 (firmware/s3) and the ESP32-U4WDH (firmware/esp32). Plain C, host-tested
// (tests/host/test_chip_link.c).
//
// Wires (docs/hardware.md "How the two chips are linked"): S3 GPIO38 (TX) -> ESP32 IO18 (RX) and
// ESP32 IO23 (TX) -> S3 GPIO48 (RX), 8N1, no flow-control lines. We write both firmwares, so each wire has exactly one
// driver by construction; the direction matches the net names (ESP32S3_TX / ESP32S3_RX).
//
// Frames are the same as on the USB link (logic/link.h): 'K' 'L' type(u8) len(u32 LE) payload crc(u32 LE).
// Both chips start at CHIP_LINK_BAUD_BOOT; the S3 then moves both to CHIP_LINK_BAUD_RUN. Messages (u32 LE):
//   S3 -> ESP32                       ESP32 -> S3
//   'P' ping (also the keep-alive)    'p' {version, uptime_ms, baud}
//   'E' echo {seq, data...}           'e' the same payload back (test pattern: chip_link_pattern)
//   'R' rate {baud}                   'r' {baud}: sent at the old rate, then the ESP32 switches, zeroes its counters
//   'T' stats                         't' {rx_good, rx_bad_crc, rx_skipped, rx_overflows, rx_errors, baud}
//   'A' audio {index, pcm[n]}         -   n mono int16 samples at 44.1 kHz; index = the S3's count of the first one
//   'F' flush {index}                 -   drop what is buffered (short fade-out); the next 'A' starts at index
//   'D' drain                         -   no more audio for now: play out what is buffered, then idle (no underrun)
//   -                                 's' status (chip_link_status_t), every CHIP_LINK_STATUS_MS
//   'O' speaker output {on}           -   on/off, kept by the ESP32 (NVS); off = disconnect, no reconnecting
//   'S' scan                          'd' device found (chip_link_device_t), once per device; then 'n' {count}
//   'C' choose (chip_link_device_t)   -   use this device from now on (kept in NVS, first in the remembered list;
//                                         turns output on)
//   'Q' query                         'i' current speaker (chip_link_device_t; empty if none), then 'k' the remembered
//                                     devices (chip_link_known_pack); both also sent whenever they change
// The ESP32 goes back to CHIP_LINK_BAUD_BOOT by itself after CHIP_LINK_FALLBACK_MS without a good frame at any other
// rate, so a rate that does not work never strands the link; the S3 pings every CHIP_LINK_KEEPALIVE_MS.
//
// Flow control (no flow-control wires): the S3 numbers every sample it sends; the ESP32 reports read_index, the
// number of the next sample it will play. sent - read_index is what the S3 has in flight or buffered, and it keeps
// that at most CHIP_LINK_AUDIO_TARGET. A lost 'A' frame only moves the ESP32's index forward, so credit never leaks.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CHIP_LINK_VERSION      4
#define CHIP_LINK_BAUD_BOOT    115200
#define CHIP_LINK_BAUD_RUN     2000000   // 0 errors at 1/2/3 Mbaud (docs/hardware.md, 2026-11-26); 2x what audio needs
#define CHIP_LINK_FALLBACK_MS  3000
#define CHIP_LINK_KEEPALIVE_MS 500
#define CHIP_LINK_STATUS_MS    20
#define CHIP_LINK_MAX_PAYLOAD  1024   // largest frame either side accepts (receive buffers are sized from this)

#define CHIP_LINK_AUDIO_RATE        44100                              // Bluetooth sender input (IDF A2DP, fixed)
#define CHIP_LINK_AUDIO_MAX_SAMPLES ((CHIP_LINK_MAX_PAYLOAD - 4) / 2)  // per 'A' frame
#define CHIP_LINK_AUDIO_CAPACITY    (CHIP_LINK_AUDIO_RATE / 2)         // ESP32 buffer: 0.5 s
#define CHIP_LINK_AUDIO_TARGET      (CHIP_LINK_AUDIO_RATE * 3 / 10)    // the S3 keeps <= 0.3 s in flight + buffered
#define CHIP_LINK_AUDIO_PREBUFFER   (CHIP_LINK_AUDIO_RATE / 10)        // 0.1 s buffered before playing starts

enum { CHIP_LINK_SPEAKER_NONE = 0, CHIP_LINK_SPEAKER_CONNECTED = 1, CHIP_LINK_SPEAKER_STREAMING = 2 };
enum {
    CHIP_LINK_FLAG_ON = 1,           // speaker output switched on
    CHIP_LINK_FLAG_HAS_SPEAKER = 2,  // a speaker is chosen
    CHIP_LINK_FLAG_SCANNING = 4,
    CHIP_LINK_FLAG_CONNECTING = 8,   // trying to reach the chosen speaker (connecting or waiting to retry)
};

typedef struct {
    uint32_t read_index;   // S3 index of the next sample the speaker gets
    uint32_t buffered;     // samples in the ESP32 buffer
    uint32_t underruns;    // times the buffer ran empty while playing
    uint32_t lost;         // samples missing from 'A' frames that never arrived
    uint32_t speaker;      // CHIP_LINK_SPEAKER_*
    uint32_t flags;        // CHIP_LINK_FLAG_*
} chip_link_status_t;

#define CHIP_LINK_STATUS_BYTES 24

// A Bluetooth device: wire format addr[6] rssi(i8) name (UTF-8, no terminator, up to CHIP_LINK_NAME_MAX bytes).
#define CHIP_LINK_NAME_MAX     40
#define CHIP_LINK_SCAN_MAX     8    // devices reported per scan
typedef struct {
    uint8_t addr[6];
    int8_t rssi;
    char name[CHIP_LINK_NAME_MAX + 1];   // "" if the device sent none
} chip_link_device_t;

// Remembered devices (paired before, so they connect without pairing mode): most recently chosen first, at most
// CHIP_LINK_KNOWN_MAX (choosing a new one drops the oldest).
#define CHIP_LINK_KNOWN_MAX    4
#define CHIP_LINK_KNOWN_BYTES  (1 + CHIP_LINK_KNOWN_MAX * (8 + CHIP_LINK_NAME_MAX))

// Puts d first in list (n devices, at most max): moves it up if its address is there (taking d's name, or keeping
// the old one if d has none), else inserts it and drops the last if full. Returns the new count.
uint32_t chip_link_known_use(chip_link_device_t *list, uint32_t n, uint32_t max, const chip_link_device_t *d);
// Wire/NVS format: count(u8), then per device len(u8) + chip_link_device_pack. n is cut to CHIP_LINK_KNOWN_MAX.
// Returns the length (at most CHIP_LINK_KNOWN_BYTES).
size_t chip_link_known_pack(const chip_link_device_t *list, uint32_t n, uint8_t *out);
// Up to max devices into list; returns how many. A truncated or malformed payload keeps the devices before it.
uint32_t chip_link_known_unpack(const uint8_t *p, size_t n, chip_link_device_t *list, uint32_t max);

// Returns the payload length (at most 7 + CHIP_LINK_NAME_MAX); a longer name is cut at a UTF-8 character boundary.
size_t chip_link_device_pack(const chip_link_device_t *d, uint8_t *out);
// False if shorter than 7 bytes. The name is cut to CHIP_LINK_NAME_MAX bytes (at a character boundary).
bool chip_link_device_unpack(const uint8_t *p, size_t n, chip_link_device_t *d);

void chip_link_status_pack(const chip_link_status_t *s, uint8_t out[CHIP_LINK_STATUS_BYTES]);
// False if the payload is too short.
bool chip_link_status_unpack(const uint8_t *p, size_t n, chip_link_status_t *s);

// Samples the S3 may send now: target - (sent - read_index), never negative (also if read_index is ahead of sent).
uint32_t chip_link_audio_room(uint32_t sent, uint32_t read_index, uint32_t target);

// Echo test pattern: payload = seq (u32 LE) followed by n - 4 pseudo-random bytes that depend only on seq (every
// byte value occurs, including the frame magic). n must be >= 4.
void chip_link_pattern(uint32_t seq, uint8_t *payload, size_t n);
// True if payload (n >= 4 bytes) is exactly chip_link_pattern(seq, ..., n) for the seq it starts with; *seq = that seq.
bool chip_link_pattern_ok(const uint8_t *payload, size_t n, uint32_t *seq);

#ifdef __cplusplus
}
#endif
