# Backlog plan, 2026-12-05 (#1 #4 #5 #6 #8 #9 #10 #11 #16, default speed, auto-play, battery)

Status: built 2026-12-05 and merged into main the same day; most of it checked on the board (docs/hardware.md
verification log). What is still open: §10. Deferred: browser upload (#12), #3, any Jan 4 deadline.

Facts this rests on (read 2026-12-05): home input uses LVGL's own gesture/click events (`ui.c` `screen_event`); the
list is an endless vertical pager with Shuffle, Audio output and the guide after the tunes; `logic/swipe_back.h` is the
only gesture code of our own. The SD volume is one raw FAT16 image with a root dir only (512 entries, 8.3 names), sized
"just big enough"; each sync rewrites the whole card at 0.3 MB/s. The app is 0.98 MB of a 3 MB slot. **All 22 of
Dad's MP3s have embedded cover art** (ffprobe). The knob does not push in (S3 has only EC1_A/B).

## 1. Navigation (#11): option A (chosen)
```
        .-----------.        .-----------.        .-----------.        .-----------.
      /   Libraries   \    /    Tunes      \    /  Now playing  \    /   Settings    \
     |   [ cover ]     |  |   [ cover ]     |  |  ( image )      |  |  Audio   Jack > |
     |  Scottish (22)  |<-|  Clare Jig      |<-|  Clare Jig      |->|  Speed   Slow > |
     |   knob/flick    |  |  knob/flick     |  |   1:23 Slow     |  |  Knob    Seek > |
      \  tap = open   /    \ Single | Set  /    \   [ >> ]      /    \  Storage 37 % /
        '-----------'        '-----------'        '-----------'        '-----------'
   (only if >1 library)  <---- swipe down   [home]   swipe up ---->   swipe right = back everywhere
```
- Swipe down = tune list (library picker first if the card holds >1 library); swipe up = settings; swipe right =
  back (existing `swipe_back`, the page follows the finger). Pages close after 20 s idle as now.
- Library picker = the same pager as the tune list: one library per page (cover of its first tune, name, count).
- **Auto-play button** where the list button was (bottom, freed by swipe down): a tap cycles
  Off → Next (▶▶) → Shuffle (⇄) → Repeat one (↻1). The Shuffle page leaves the list. Rejected: B (settings back
  inside the list, against #9), C (gear button: small target on the ring band).

## 2. Gesture rule (#8)
**Why the old swipe failed** (LVGL 8.4 `lv_indev.c`): (a) gestures count only samples that move ≥ 3 px per 20 ms
read (150 px/s). A slower sample resets the sum, and it needs > 50 px, so a slow or curved swipe never fires.
(b) On release LVGL still sends SHORT_CLICKED whenever nothing scrolled (`:973`), so an unrecognised swipe = play/pause.
(c) The long-press timer ignores movement (`:919`), so a swipe lasting > 400 ms before (a) fires = volume mode.
(d) A swipe that starts on the ring band goes to the ring object = speed change.

**New rule:** one host-tested classifier `logic/touch_gesture.h` (extends the `swipe_back` pattern), fed the raw point
every 20 ms. It is used on home, the picker and settings. LVGL clicks on home are ignored; LVGL scrolling still runs
the lists.
- Press: remember the start point and time. Nothing acts on press.
- Slop **12 px** (same as the list and swipe_back). Inside it: tap candidate. Past it: a drag, **never a tap or
  long-press after that** (`lv_indev_wait_release` stops LVGL's click). The axis is fixed at slop exit by whichever of
  |dx|, |dy| is larger.
- Long-press: held **400 ms** inside the slop → hold action (volume, or seek in knob mode 2), fires while held.
- **Decide on release:** swipe down/up if |dy| ≥ **60 px**, or ≥ 30 px at ≥ **400 px/s**; otherwise nothing (no tap).
  Swipe right = `swipe_back` (120 px, or 40 px + 500 px/s). Swipe left: nothing.
- Tap: released inside the slop, < 400 ms. Auto-play button → cycle mode. Ring band (r ≥ 146) → speed segment.
  Anywhere else → play/pause after the 300 ms double-tap wait (`tap_detector`). A drag from the ring band is a swipe,
  so pulling down from the top edge works. While the screen is dark, the first touch or knob click only wakes it.

## 3. Settings (#10), stored in S3 NVS `player/*` unless noted
| Item | Stored | Default |
|---|---|---|
| Audio output: Jack \| Bluetooth, remembered devices, + Add (existing page, moved) | ESP32 NVS `speaker/*` | Jack |
| **Default speed** Slow \| Medium \| Fast | `def_speed` u8 | Slow |
| Knob: turn = seek ±2 s, hold = volume **or** turn = volume, hold = seek | `knob_mode` u8 | turn = seek |
| Brightness 25/50/75/100 % | `bright` u8 | 100 % (as now) |
| Storage used (read-only): "37 % · 180 of 480 MB" | computed at boot | — |
| Version (footer) | build | — |

Auto-play mode is on home but stored as `autoplay` u8 (default Off = today's behaviour). Stays on home: play/pause,
double-tap restart, ring speed taps, hold, battery icon. Single | Set stays on list pages. Fixed behaviour, not
settings: screen dim/off timing, list idle-close. Removed: How it works (#6) and its `guide_seen` key (left unused).

**Default speed, exact rule** (new `logic/` function, host-tested): every tune *chosen* (list tap, auto-play,
shuffle) starts at the start of the default speed's ring segment. Slow = first segment, Fast = last, Medium = middle
(on a 2-segment tune: Slow; on 1 segment: that one). Resume after power-off keeps the exact saved position, as now.
**Auto-play:** Next, Shuffle and Repeat one play **only the default-speed segment**, then a 300 ms pause, then the
next tune's segment (Next = list order with wrap; Shuffle = `shuffle_pick`; Repeat = same segment again). Auto-play
plays single tunes (as Shuffle does now). The next tune is prepared ahead using the existing two-lane handover from
sets of two (`player_task.c`, `logic/program.h`), so there is no gap or underrun.

## 4. SD layout: INDEX.BIN **v5** (designed once for #1 #4 #5 #16)
- Still one raw FAT16 volume, **root dir only, 8.3 names** (subdirectories aren't needed). `ROOT_ENTRIES` goes from
  512 to 1024 (+16 KB) and sync-tunes refuses above that. Files: `INDEX.BIN`, `Tnnnn.MP3`, optional `Innnn.IMG`.
- v5 adds a **library table** {id = FNV-1a of the name, name, first tune, count}; tunes are sorted by library, then
  title. Each tune record adds `library` (u8) and `image` (8.3 name or empty). Tune IDs stay title-based and unique
  within a library; partners resolve within a library. The resume key becomes (library id, tune id): new NVS
  `player/lib_id`, missing = first library. The firmware still reads v2 to v4 (one unnamed library, no images). New
  golden fixture `index_v5.bin`, shared with the Python tests.
- **Image file:** LVGL 8 `lv_img_header_t` + RGB565 pixels, **byte-swapped** (`LV_COLOR_16_SWAP=y`). The circle is
  already cut and anti-aliased **onto black** (the background is pure black), so there's no alpha channel: 2 B/px,
  fastest blit. sync-tunes makes it with ffmpeg (crop to a centre square, scale) and stdlib Python (circle mask,
  RGB565). The firmware uses `fopen`, reads the file into PSRAM and calls `lv_img_set_src` from memory (no LVGL file
  system), then draws a thin `lv_arc` in the tune colour. Cache: the current tune and the visible list pages ±1.
- Image sources: Dad's library = embedded MP3 art, extracted automatically. Teacher tunes =
  `markers/<lib>/<title>.jpg|png` if present (made once, by hand or with a small OpenAI script; never regenerated
  automatically). Otherwise the colour icon is shown.
- **See images before committing:** first `./sync-tunes --preview-images`, which writes a Mac-only page of 360 px
  round mock screens at 96 / 112 / 128 px (home + list page) using real covers. Then the board shows the test set. A
  size is chosen only after you've seen both; the pause bars (y −122) move if the image needs that space.
- **#16:** used = FAT volume size; usable = min(card bytes, 2 GiB FAT16 limit). Never `statvfs`: the volume is
  always about 99 % full by design. sync-tunes prints the same figure.
- **#4:** `./sync-tunes --library own --library scottish_tunes` builds one image. `--new-library NAME` creates
  `recordings/NAME/` + `markers/NAME/library.txt` from a template.
- **Test set:** `recordings/test/` + `markers/test/` hold 3 tunes: a paired set of 2 from your recordings, plus 1 of
  Dad's tracks with 3 speeds and cover art. That's about 10 MB, so each sync takes ~35 s instead of 3.5 to 14 min.
  It's used for every step below; a full sync restores your library at the end of each step.

## 5. Order of work (each step: `./test`, test-set sync, your yes/no check, commit)
```
#6 ─> #8 gestures ─┬─> settings (#9/#10, default speed, #16) ─> auto-play
test set ──────────┤
                   └─> #5 picker ─┐
INDEX v5 + sync-tunes ─────────┬──┴─> #4 multi-library
image preview (Mac) ─> on board┴─> #1 images
backlight dim/off (needs #8 wake rule) ;  ESP32 light sleep (independent, de-risk first)
```
| # | Step | Effort |
|---|---|---|
| 1 | Test set library + #6 remove guide | S |
| 2 | #8 classifier, swipe down/up, list button removed; touch-trace logging build | M |
| 3 | Settings page (reuses Audio output rows): default speed, knob mode, brightness, #16 | M |
| 4 | Auto-play (Off/Next/Shuffle/Repeat one, default-speed segment only) | M |
| 5 | Backlight: dim after 20 s idle, off after 60 s while playing, off after 2 min paused; LVGL redraw paused while dark | S |
| 6 | INDEX v5 + sync-tunes (libraries, image field, root 1024) | M |
| 7 | #1 image preview → pipeline → firmware | M + M |
| 8 | #5 library picker + #4 multi-library upload | M |
| 9 | ESP32 sleeps while Jack is selected (below) | M |
Cut first if time runs short: 8, then 9.

## 6. Battery
- **Backlight** is the largest load we control (step 5). Cheap, no hardware risk.
- **ESP32 while Jack is selected:** deep sleep doesn't fit this board. The S3 can't wake it (its UART RX IO18 is not an
  RTC pin, the S3 has no line to the ESP32's EN, and IO2/4/21/33 go nowhere), and XSMT (IO32) must stay high or the jack
  goes silent. **Light sleep fits:** Bluetooth controller off, CPU sleeping, GPIO wake on IO18. The S3 sends a wake
  byte and retries until the ESP32 answers. Pins keep their level in light sleep, so XSMT stays high. Choosing
  Bluetooth then takes about 1 to 4 s (stack restart + reconnect). **De-risk first** with a small ESP32 test: sleep,
  wake from an S3 byte, jack still audible. That needs `./flash-esp32 --yes`, only with your OK.
- **Measuring without a meter:** a battery run-down test (full charge, jack playback on loop, the S3 saves its uptime to
  NVS every 5 min), before and after. That's two runs of several hours; optional.
- Later, if needed: CPU frequency scaling (`CONFIG_PM_ENABLE`), touch interrupt instead of polling while dark.

## 7. Risks and hardware tests
- **Gestures:** host tests with synthetic traces. Then a build that logs each touch (dx, dy, ms, class): you do 20 each
  of tap, slow and fast swipe down, swipe up, swipe right, hold, and pull-down from the top edge. Pass: 20/20, and
  no swipe ever triggers play/pause, volume or a speed change.
- **SD speed / underruns:** image reads share the SDMMC bus with MP3 streaming. Flick the list fast for 5 min on
  Bluetooth (worst path): 0 underruns logged. Auto-play: 10 handovers on Bluetooth, 0 underruns.
- **Render speed:** a temporary `LV_USE_PERF_MONITOR` while scrolling images; keep ≥ 30 fps, else use smaller images.
- **PSRAM/flash:** log free internal and PSRAM heap at boot and with the list open (INDEX for 2 libraries plus
  seconds tables ≈ 300 KB, in PSRAM). The app stays under 1.5 MB.
- **Bluetooth path:** moving it to settings must not change it. Re-run the Jack ↔ Bluetooth switch (known: 1 underrun,
  not yet investigated) and 5 min of Bluetooth playback with the screen dark: 0 underruns.
- **Format:** an old v4 card boots on the new firmware (one library, colour icons) before any re-sync.

## 8. Decided (2026-12-05)
Navigation A · default speed setting, Slow by default · auto-play on home, default-speed segment only · knob mode =
seek ⇄ volume · see images on the Mac and the board before committing · 3-tune test set · ESP32 sleep while Jack (light
sleep, see §6) · knob has no push · no card reader access, no power meter · no Jan 4 deadline · #3 and #12 later.
No open questions; the image size is chosen at step 7.

## 9. Built so far, and the board checks still to do (2026-12-05)

Built on branch `backlog` without the board: each commit builds and passes `./test`. Nothing below has run on the board.
Order for the session with the board: `./flash`, then `./sync-tunes --library test` (about 20 s), then go through the
list, then sync the real library back. Every touch is logged (`touch: ...`), so `./logs 300 --reset none` during the
checks gives the evidence for docs/hardware.md.

| Step (commit) | Check on the board (yes/no) |
|---|---|
| 1 Guide removed, test library (ad1f334) | No "How to use" on first start or in the list; the test card shows 3 tunes |
| 2 Gestures (8989643) | 20 each: tap = play/pause; slow and fast swipe down = list; hold = volume; pull-down from the top edge = list; swipe right in the list = back (follows the finger). Never play/pause, volume or a speed change from a swipe. Ring taps still choose speeds |
| 3 Settings (8e2c879) | Swipe up opens Settings; Audio opens the Jack \| Bluetooth page and back returns to Settings; Start speed Slow/Medium/Fast: a tune picked from the list starts there; Turn knob = Volume swaps turn and hold; Brightness steps visibly; Storage % and MB look right |
| 4 Auto-play (a17c46b) | The bottom button cycles Off/Next/Shuffle/Repeat (line under the time names it); with Next, the start speed plays then the next tune follows after a short pause, clean on the jack **and** on Bluetooth (0 underruns in the log); Repeat repeats the speed; the list has no Shuffle page |
| 5 Screen (1bf4c73) | On battery: dims at 20 s, dark at 1 min playing / 2 min paused; the first touch or click only wakes it; on USB it only dims |
| 6 INDEX v5 (def1a69) | The old v4 card still plays before re-syncing; a v5 sync of one library plays as before; the resume point survives a power cycle |
| 7 Pictures (ae1e1ab) | First look at the preview page (`./sync-tunes --library scottish_tunes --preview-images`) and choose the size (IMAGE_SIZE); then on the board: picture in place of the icon with a ring in the tune colour, on the list pages too; pause bars on the picture; no underrun while flicking the list on Bluetooth |
| 8 Library picker (7b0d7a6) | `./sync-tunes --library test --library scottish_tunes`: swipe down shows the two libraries; tap opens that library's list; swipe right goes back to the libraries, again goes home; auto-play Next stays inside the library |
| 9 Sleep test (4864bfa) | Only with your OK: `./flash-esp32 --sleep-test --yes 60` (plug flipped), then plug back to the S3 and play on the jack: does the jack stay clean? The ESP32 log shows the wakes (flip the plug for its log). Then `./flash-esp32 --yes` puts the app back. If both answers are good, the next step is the real feature: a sleep command in the link protocol |

Open after the checks: the image size; whether 60 s / 2 min suit you for the dark screen; whether the test library
should change.

## 10. After the board session of 2026-12-05 (merged into main)

Checked on the board: gestures; swipe left/right = next/previous tune; back the way a page came (list and picker
up, Settings down, Audio output right); tunes and libraries side by side; Settings; auto-play; 96 px pictures; the
one-column layout with a 40 px time; two libraries (own + scottish_tunes, now on the user's card).

Changed after the board was unplugged (6ec5d9e), **checked on the board later the same day**: the ring highlights the speed
playing (wider, bright; the others dimmed); auto-play has three modes (Play in order, Shuffle, Repeat speed; no Off),
named where the speed name is; "Skip ±2 s" instead of "Seek".

Settled since: the boot underrun is the output moving to the speaker (a miscount, nothing audible); the screen goes
dark on battery; auto-play and pictures work over Bluetooth. Left: a battery run-down test on the jack decides
whether the ESP32 sleep is worth building (if so, first just its radio off + a slower clock while the jack is used);
does Shuffle earn its place on a full library.
