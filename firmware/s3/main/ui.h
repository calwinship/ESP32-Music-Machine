// Screen and input routing (LVGL). Call ui_start() once after bsp_display_start() and player_task_start().
//
//                    | home (now playing)        | tune list / libraries     | settings / audio output
//   knob             | skip +/-2 s per click (*)      | move to the next tune     | scroll the rows
//   tap              | play/pause                | play the tapped tune      | rows and buttons
//   double-tap       | restart the current speed | -                         | -
//   ring (edge) tap  | play that speed from its start
//   auto-play button | (bottom) next mode: Play in order -> Shuffle -> Repeat speed; the speed line names it
//   hold (0.4 s)     | 3 s window: the knob sets the volume (*)
//   swipe down       | the tune list (several libraries: the picker first) | -   | settings: back (rows at top)
//   swipe up         | settings                  | back (follows the finger) | -
//   swipe left/right | next / previous tune      | move between tunes        | audio output: right = back
// Back is always the way a page came in: the list comes down from the top (back = up), Settings up from below
// (back = down), the Audio output page in from the right (back = right).
// (*) Settings "Turn knob: Volume" swaps these: turning sets the volume, the hold window skips.
// Home touches are classified by logic/touch_gesture.h (decided on release; a drag is never a tap) and logged
// ("touch: ..."). Auto-play (not Off): when the speed playing ends, the next tune (list order or random) starts at the
// start speed, or the same speed plays again (player_task.h). Tune list: the centred tune is shown big (icon, title,
// sub line), one library's tunes only (the picker chooses which; swipe right there goes back to it). It closes after a tap on a tune, a swipe right, or LIST_IDLE_MS without input; a tap that stops a
// moving list only stops it. Settings (logic/prefs.h, NVS via settings.h): Audio (opens the Audio output page: Jack |
// Bluetooth, remembered devices, + Add device), Start speed (every tune chosen starts there), Turn knob, Brightness,
// Storage used, firmware version.
// Ring: the whole tune, one segment per speed; the speed playing is wider and bright (played part full, the rest
// faint), the others narrower and dimmed.
// Under the time: the current speed's name in its colour. Pause bars at the top while paused.
// Background pure black; the tune's colour is only on its icon.
// Battery icon (top): level from logic/battery.h, only while on battery (hidden on USB).
// Boot: the backlight stays off until the first screen is drawn, then fades in (no white flash).
// Battery (logic/screen.h): no input for 20 s dims the screen; it goes dark after 1 min while a tune plays, 2 min
// otherwise (on USB it only dims). Dark: nothing is redrawn, and the first touch or knob click only wakes it.
#pragma once
#include <stdint.h>

void ui_start(int32_t volume);
// Sync mode (instead of ui_start): "Syncing tunes", a percentage (ui_sync_progress; < 0 hides it) and a hint.
void ui_sync_start(void);
void ui_sync_progress(int percent);
