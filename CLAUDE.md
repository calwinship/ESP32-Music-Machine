# ESP32-S3-Knob-Touch-LCD-1.8 firmware

Waveshare dual-MCU board: **ESP32-S3R8** (our app) + **ESP32-U4WDH** (`firmware/esp32`: Bluetooth speaker output,
in progress; factory image backed up, `docs/backups.md`).
**Hardware facts (pins, chip ownership, inter-chip links, verification log): `docs/hardware.md`.** Read it before touching hardware code.

## Commands (repo root)
- `./build`: build `firmware/s3`
- `./flash [secs]`: build + flash the **S3 only** + print boot logs (default 8 s)
- `./logs [secs] [--reset none]`: capture logs without a TTY (resets the board unless `--reset none`)
- `./flash-esp32`: build `firmware/esp32`; `./flash-esp32 --yes [secs]` also flashes the **ESP32-U4WDH only** (CH340
  `1a86:7523`, plug flipped, 115200 baud) + boot log. Only with the user's OK for that flash. ESP32 logs:
  `./logs <secs> -p <CH340 port> --allow-non-espressif --reset classic`
- `./test`: host unit tests: `components/logic` (cc + ASan/UBSan) and `tools/sync_tunes.py` (Python), no board needed
- `./sync-tunes [--wipe-card] [--built-in] [--no-flash]`: `recordings/*.m4a` → MP3 +
  `INDEX.BIN` → FAT image → **SD card** (default, 96 kbps, own FAT16 builder, written through the running firmware over
  USB: `tools/board_link.py`, ~0.3 MB/s) or, with `--built-in`, **only** the S3 `tunes` flash partition (32 kbps,
  fatfsgen + parttool, ~2–3 min). A card without tunes is only erased with `--wipe-card`. Cache/images in `build-tunes/`
  (after each run, cache files no library uses any more are deleted; recordings never).
  `--library NAME`: another board's tunes from `recordings/NAME/` + `markers/NAME/` (Dad's board: `scottish_tunes`,
  bought MP3s; its `library.txt` `speeds: 60 75 100` renders each speed with Rubber Band, exact starts). Repeat it for
  several libraries on one card (`own` = recordings/ + markers/); `library.txt` `name:` = picker name.
  `--new-library NAME` makes the folders; `--preview-images` writes a mock-screen page of the tune pictures and stops.
  `markers/test/`: 3-tune test library (`--library test`, ~20 s) for quick board checks; sync the real one back after
- `./mark "<title>" [--all]`: interactive (afplay): check / re-tap each play start by ear; rewrites the markers file
  (keeps icon/colour) only after the user confirms. Needs a person at the keyboard: don't run it yourself (it plays audio)
- `. tools/idf_env.sh`: ESP-IDF shell for manual `idf.py` use
- `tools/gen_fonts.sh`: regenerate `firmware/s3/main/fonts/` (Latin-1 text with fadas, 64 px digits, tune icons from
  `tools/icons.txt`) with `npx lv_font_conv@1.5.2`; output is committed, so only needed when glyphs change
- `tools/fetch_vendor.sh`: re-create the gitignored `docs/vendor/` (Waveshare demos, schematic, datasheets), checksum-verified

## Toolchain (pinned)
- **ESP-IDF v5.5.6** at `~/esp/v5.5.6/esp-idf`, CMake 3.30.2 (idf_tools), Homebrew Python 3.12 (3.14 breaks `export.sh`).
  Chosen 2026-11-14: last 5.x line, supported until ~Jan 2028; the vendor drivers run on it unmodified (verified on hardware).
  It is past its 12-month "in service" period; v6.x needs driver porting. Revisit before ~mid-2027.
- Components pinned in `firmware/s3/components/bsp/idf_component.yml`: `esp_lcd_sh8601` 1.0.0, `lvgl` 8.4.0; in
  `firmware/s3/main/idf_component.yml`: `esp_audio_codec` 2.6.2 (prebuilt MP3 decoder). `dependencies.lock` is committed.
  Its CMake adds an unquoted `-L` that breaks on the space in this repo's path; `firmware/s3/CMakeLists.txt` drops it.

## Layout
- `firmware/s3/main/`: app wiring and UI (thin); `player_task.c` = program (one tune, or a set of two: `logic/program.h`)
  -> per-tune lane (file + MP3 decoder; the next lane is prepared ahead) -> output (decisions live in logic);
  `ui.c` = home screen (home touches: `logic/touch_gesture.h`, decided on release), timeline ring, auto-play button,
  library picker, endless paged tune list of one library (`logic/list_wrap.h`), Settings page (swipe up), Audio output
  page (Jack | Bluetooth, remembered devices, search), tune pictures (PSRAM cache), screen dim/dark, sync screen
  (input table in `ui.h`); `settings.c` = NVS (`settings_u8` one-byte settings);
  `link_task.c` = USB link to sync-tunes (player mode: info + restart into sync mode; sync mode: SD writes)
- Storage: tunes mount read-only at `/tunes` from the SD card if it holds `INDEX.BIN`, else from the `tunes` partition
- `firmware/s3/components/bsp/`: board drivers; pins only in `include/bsp/board_pins.h`
- `firmware/esp32/`: ESP32-U4WDH app (shares `components/logic`); pins only in `main/pins.h`. `bt_source.c` = A2DP
  source to the speaker chosen on the S3 (up to 4 remembered devices in its NVS, connect without pairing mode),
  `link.c` = UART link to the S3
- Bluetooth speaker output: S3 `main/audio_out.c` picks jack or speaker (speaker whenever the ESP32 reports one
  streaming; SD tunes only, 44.1 kHz); `main/esp32_link.c` + `bsp_esp32.c` = UART link (2 Mbaud, flow control);
  protocol `logic/chip_link.h` (same frames as `link.h`), ESP32 buffer `logic/audio_ring.h`
- `firmware/s3/components/logic/`: pure C, **no ESP-IDF headers** (knob, CST816, INDEX.BIN parser, seek maths, player
  state, controls, battery level, list wrap, `look.h` speed colours + timeline-ring geometry, `link.h` USB link frames + CRC,
  `touch_gesture.h`, `prefs.h` settings meanings + auto-play, `screen.h` dim/dark timing)
- `tests/host/`: tests for `logic` (incl. vendor knob equivalence; INDEX.BIN golden fixture shared with Python) and `sync_tunes.py`
- `tools/monitor.py`: serial capture; survives USB re-enumeration; `--print-port` gives the S3 port only
- `recordings/`: the user's `.m4a` memos (gitignored; file name = title). `recordings/not-synced/` is ignored by sync
- `markers/<title>.txt` (git-tracked): start time of each play. For a recording without one, sync-tunes guesses every
  play start (play 1 by loudness, later plays by tempo: `propose_play_starts`, measured on the 16 hand-set files) and
  writes it automatically (user's request, 2026-11-26). Existing files: changed only by the user (`./mark` or by hand);
  **never overwrite or edit one without asking.** Format: `markers/README.md`
- `markers/` files may also set `icon:` (name from `tools/icons.txt`), `colour: #RRGGBB` and `artist:` (default: the
  recording's artist tag); all go into INDEX.BIN (v4 added the artist, shown under the title; v5 a library table and a
  picture name per tune; firmware reads v2-v5). Tune pictures: `markers/<lib>/<title>.jpg|png`, else next to the
  recording, else its cover art; made round on the Mac (LVGL RGB565 swapped, `IMAGE_SIZE` in sync_tunes.py), SD only
- `markers/sets.txt` (git-tracked, the user's): sets of two, `Title A + Title B` per line; INDEX.BIN v3 stores each
  tune's partner (firmware still reads v2). The chosen tune plays first; section N = A play N then B play N, 300 ms
  pause between; uneven play counts keep first/last. Single | Set on a paired tune's list page; resume keeps the mode
- Tunes: MP3 CBR mono (listening test 2026-11-15). SD card: 96 kbps (blind test 2026-11-25), **44.1 kHz** (2026-11-26:
  the Bluetooth sender's fixed input rate, so the board never resamples). Flash: 32 kbps (what fits), 32 kHz, jack only.
  The firmware takes the rate per tune from INDEX.BIN; tune ID = FNV-1a of the normalised title
- `docs/backups.md`: factory S3 flash backup checksum (file in `~/esp/backups/`, outside git)
- `docs/plan-backlog.md`: backlog plan approved 2026-12-05 (navigation, gestures, settings, INDEX v5, pictures,
  auto-play, battery); built and merged 2026-12-05, mostly checked on the board (verification log). Still open: §10
- `docs/recording-feasibility.md`: on-board recording vs phone upload (study 2026-12-03; recommendation: keep phone → Mac)

## Rules
- **Never claim something works on hardware without log evidence or the user's confirmation.** You can't see the
  screen or hear audio: ask specific yes/no questions. Record results in the `docs/hardware.md` verification log.
- **Flash the ESP32-U4WDH only with `./flash-esp32 --yes`, and only after the user agrees to that flash.** Never erase
  it or open its port without asking. Our ESP32 firmware must drive XSMT (IO32) high, or the jack goes silent. Its port
  appears when the USB-C plug is flipped (WCH CH340 `1a86:7523`). Always take the port from `monitor.py --print-port`;
  never run `idf.py flash` without `-p`.
- **Keep drivers separate from logic.** Anything decidable without hardware goes in `components/logic` with host tests.
- **Never guess a pin.** Use only pins in `docs/hardware.md`; mark anything unconfirmed UNVERIFIED.
- **Commit after each working step** (`./test` passes; hardware steps verified as above).
- Don't use `idf.py monitor` (needs a TTY); use `./logs`.
- New user communication: user is new to ESP-IDF; explain choices briefly; stop after each agreed phase.

## Gotchas (details in docs/hardware.md)
- DAC mute pin XSMT is driven only by the ESP32 (IO32) and floats otherwise. If S3 audio is silent, suspect it first.
- Vendor audio demo uses left-justified I2S but the DAC is wired for standard I2S (FMT=GND). Our code uses Philips (plays
  correctly); whether the vendor's format was wrong is still UNVERIFIED. Volume 0-10 (3 dB steps) in NVS `player/volume`.
- DAC rates without MCLK: only 16/32/44.1/48 kHz (no 22.05/24 kHz). Verified: 32, 44.1, 48 kHz.
- Every S3 GPIO is already assigned; there are no spare pins.
- Opening USB-Serial-JTAG with the wrong DTR/RTS order resets the chip; `monitor.py` handles it.
