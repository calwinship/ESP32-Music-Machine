// Screen and input routing (LVGL). Call ui_start() once after bsp_display_start() and player_task_start().
//
//                    | home (now playing)        | tune list open            | audio output page
//   knob             | +/-2 s per click          | move to the next tune     | scroll the device list
//   tap              | play/pause                | play the tapped tune      | buttons and rows
//   double-tap       | restart the current speed | -                         | -
//   ring (edge) tap  | play that speed from its start
//   hold (0.4 s)     | volume mode (3 s): the knob sets volume 0-10
//   swipe down       | open the tune list        | (scrolls the list)        | -
//   swipe right      | -                         | back (follows the finger) | back (follows the finger)
// Home touches are classified by logic/touch_gesture.h (decided on release; a drag is never a tap) and logged
// ("touch: ..."). Tune list: the centred tune is shown big (icon, title, sub line); after the tunes come the menu
// pages (menu-colour ring and icons): "Shuffle" and "Audio output" (Jack | Bluetooth, remembered devices, + Add
// device; a Back button). It closes after a tap on a tune, a swipe right, or LIST_IDLE_MS without input; a tap that
// stops a moving list only stops it.
// Ring: the whole tune, one segment per speed (slow teal, medium amber, fast coral), played part bright.
// Under the time: the current speed's name in its colour. Pause bars at the top while paused.
// Background pure black; the tune's colour is only on its icon.
// Battery icon (top): level from logic/battery.h, only while on battery (hidden on USB).
// Boot: the backlight stays off until the first screen is drawn, then fades in (no white flash).
#pragma once
#include <stdint.h>

void ui_start(int32_t volume);
// Sync mode (instead of ui_start): "Syncing tunes", a percentage (ui_sync_progress; < 0 hides it) and a hint.
void ui_sync_start(void);
void ui_sync_progress(int percent);
