# Flash backups

Backups live **outside the repo** in `~/esp/backups/`. Only their checksums are recorded here.

| File | Chip | Range | SHA-256 | Verified |
|---|---|---|---|---|
| `knob-s3-factory-44bd8d7aa650-2026-11-14.bin` | ESP32-S3 (MAC 44:bd:8d:7a:a6:50) | 0x0–0xFFFFFF (16 MB) | `612016638a25708db24d3828c95c804628817df7ebde83ade150e3e2148b81ea` | `esptool verify_flash` digest matched, 2026-11-14 |
| `knob-esp32-factory-483fdad40898-2026-11-26.bin` | ESP32-U4WDH (MAC 48:3f:da:d4:08:98, rev v3.1) | 0x0–0x3FFFFF (4 MB) | `c29c912ed703fe5d3a25f754661c2b40cc4b0d520781df3c27b32f17fba5e580` | `esptool verify_flash` digest matched, 2026-11-26 |

Notes
- Taken before the first flash, using `esptool.py --baud 921600 read_flash 0 0x1000000 <file>` (IDF v5.3.2, esptool 4.13.0).
- The shipped S3 firmware is **not** the vendor's `WX-ESP32S3-KNOB_V1.2.bin`: 510 of that file's 523 4 KB blocks differ from this
  backup. Restore from this backup, not the vendor BIN.
- Restore (S3 only): `esptool.py --port <port> write_flash 0 ~/esp/backups/knob-s3-factory-44bd8d7aa650-2026-11-14.bin`
- ESP32-U4WDH: taken before its first flash (it now runs `firmware/esp32`, flashed 2026-11-26) (Bluetooth speaker work) through the CH340 bridge (`/dev/cu.usbserial-10`) with
  `esptool.py --chip esp32 read_flash 0 0x400000 <file>` at the **default 115200 baud**: 921600 and 460800 failed with
  "Invalid head of packet" (serial noise), 115200 took 377 s. Only reads were done; nothing was written.
- The vendor `ESP32-KNOB_ESP32_0.bin` (1.1 MB) matches this backup except 6 of its 277 4 KB blocks (first difference at
  0x9000, the usual NVS offset, so probably per-board data). Still restore from the backup, not the vendor BIN.
- Restore (ESP32 only, CH340 port `1a86:7523`, plug flipped): `esptool.py --chip esp32 --port <port> write_flash 0 ~/esp/backups/knob-esp32-factory-483fdad40898-2026-11-26.bin`
