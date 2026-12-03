# Recording tunes: what is possible (study, 2026-12-03; no code)

Question: can the board record a tune (3 plays, a tap at each new play), or should recordings keep coming from the
phone? Facts below come from `docs/hardware.md`, the vendor demo and the `esp_audio_codec` 2.6.2 headers and README in
`firmware/s3/managed_components/`. **UNVERIFIED** = not measured on this board.

## 1. Microphone and pins
- **The board already has a microphone:** MSM261D4030H1CPM, a PDM MEMS mic on S3 GPIO45 (clock) / GPIO46 (data), read
  with I2S0 in PDM RX mode (SCH p4, p2). The vendor demo records it at **44.1 kHz mono**. On 2026-11-14 its loopback
  (mic → S3 → DAC → jack) played the knob clicks back. The player uses I2S1 for the DAC, so recording and playing can
  run at the same time.
- **There are no free S3 GPIOs:** every pin the schematic exposes is used. An I2S MEMS mic such as the INMP441 needs 3
  pins (SCK, WS, SD), so it could only replace something; it also isn't needed.
- **Quality:** the mic's SNR and frequency response are UNVERIFIED (its datasheet isn't in `docs/vendor/`). How a fiddle
  or flute in a room sounds through it, from inside the case, is also UNVERIFIED. First step of any on-board recording
  work: record 30 s to a WAV file and listen on the Mac.

## 2. Storage and encoding
- **There is no MP3 encoder:** `esp_audio_codec` 2.6.2 encodes AAC-LC, ADPCM, Opus, PCM, SBC, LC3, G.711/G.722 and
  AMR (`include/encoder/impl/`). MP3 would need a new library, which this project avoids. The tunes on the board stay
  MP3 because `./sync-tunes` re-encodes every recording on the Mac anyway.
- **AAC-LC encodes in real time easily:** 12.9 % CPU on an ESP32-S3R8 for 48 kHz *stereo* at 90 kbps (codec README),
  so mono needs less. Its mono bitrate floor depends on the rate: 44.1 kHz needs ≥ 57 kbps, 32 kHz ≥ 33 kbps,
  16–22 kHz ≥ 22–25 kbps. **32 kbps mono is only possible at ≤ 24 kHz**, which is fine for speech but dull for
  music.
- **IMA-ADPCM** (4:1, 2.7 % CPU, ~10 B of state) is the simplest and most robust choice: any cut-off file still plays,
  and ffmpeg reads it.

| Format (mono) | Size per minute | On the card's free 440 MB | In the 13 MB flash partition |
|---|---|---|---|
| 32 kbps (AAC at ≤ 24 kHz) | 0.24 MB | ~30 h | ~55 min (but it is full of tunes) |
| AAC 44.1 kHz 64 kbps | 0.48 MB | ~15 h | ~27 min |
| IMA-ADPCM 44.1 kHz (176 kbps) | 1.3 MB | ~5.5 h | ~10 min |
| WAV 16-bit 44.1 kHz | 5.3 MB | ~80 min | ~2.5 min |

- **The catch is where to write.** Today `./sync-tunes` writes the card as **one FAT16 volume just big enough for the
  tunes** (no partition table), and the player mounts it **read-only**. Recording needs a second, writable area: a
  partition table with a "REC" FAT volume in the free ~400 MB. That means changing the image builder, the mount code
  and the "never leave a half-valid card" order of writes.

## 3. On-board workflow and round-screen UI
A **Record** menu page, next to Shuffle:
1. Tap the big red dot in the centre to start. The time counts up in the 64 px digits, and the ring fills slowly as
   minutes pass.
2. **Tap anywhere: a new play starts here.** Each tap drops a tick on the ring and shows "Play 2", "Play 3" under the
   time (the speed colours). The knob does nothing while recording, so no accidental seeks.
3. **Hold to stop.** "Saved · 3 plays" appears, with the file named by date and time, since there is no keyboard.
4. At the next `./sync-tunes`, the Mac copies the new recordings into `recordings/`, and their taps into
   `markers/<title>.txt`. Today the USB link only *writes* the card, so this also needs a "read file" command.
   You rename the file, and it becomes a normal tune.

Playing a new recording on the board before that sync would need a WAV/ADPCM path in the player and an index made on
the board. That is extra work with little benefit.

## 4. Phone instead: getting its recording onto the board
- **Today (works, no new code):** Voice Memo → AirDrop/iCloud to the Mac → `recordings/` → `./sync-tunes`. Play
  starts are guessed automatically and can be fixed with `./mark`.
- **Wi-Fi upload page served by the S3:** the S3 has 2.4 GHz Wi-Fi and the app slot has room. But the board would
  then have to do what the Mac does:
  - turn the `.m4a` into a seekable tune: it decodes AAC, but **4 of 16 Voice Memos have mdat before moov and fail**
    (`docs/hardware.md`, 2026-11-16);
  - build the index;
  - guess the play starts.
  All of that is large work, or the result plays from 0:00 with no speeds.
- **USB mass storage:** the S3 has one USB port, which today carries the console, the logs and the sync link. MSC
  would replace them. The Mac still has to build the tunes, so all it gains is faster copying than the link's
  0.3 MB/s. A phone can't drive it usefully either.

## Recommendation and rough effort
| Option | Effort (sessions like the ones so far) | Verdict |
|---|---|---|
| Phone → Mac → `./sync-tunes` (today) | 0 | **Keep as the main route**: best quality, markers guessed, nothing new can break |
| On-board recording (ADPCM 44.1 kHz to a REC area, tap markers, pulled in at sync) | ~5: mic test 1, card layout + mount 2, record page 1, sync read-back 1 | **Worth it only if you want to record without the phone.** Do the 30 s mic test first and decide by ear |
| Wi-Fi upload of a phone memo | ~5–7 | Not recommended: it duplicates the Mac pipeline on the board, worse |
| USB mass storage | ~2–3 | Not recommended: costs the USB console and link for little gain |

Suggested next step, if any: a one-session **mic test**. A temporary build records 30 s from the PDM mic and sends
it to the Mac over the USB link as a WAV (the card has no writable room yet); then listen on the Mac to judge whether
on-board recording is worth building.
