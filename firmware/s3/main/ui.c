#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/bsp.h"
#include "esp32_link.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "logic/battery.h"
#include "logic/chip_link.h"
#include "logic/controls.h"
#include "logic/list_wrap.h"
#include "logic/look.h"
#include "logic/prefs.h"
#include "logic/screen.h"
#include "logic/swipe_back.h"
#include "logic/touch_gesture.h"
#include "player_task.h"
#include "settings.h"
#include "ui_fonts.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const char *TAG = "ui";

#define UI_REFRESH_MS     100
#define CONTROLS_MS       20
#define VOLUME_SAVE_MS    2000   // save volume this long after the last change (limits flash writes)
#define LIST_IDLE_MS      20000  // the list closes after this long untouched (8 s was too quick, 2026-11-26)
#define REVEAL_TIMEOUT_MS 1500   // light the screen by then even if the player hasn't reported a tune
#define FADE_IN_MS        180
#define BATTERY_SAMPLE_MS 2000
#define BATTERY_LOG_MS    60000
#define RING_INNER_R      170    // inner edge of the perimeter ring (352 px arc, 6 px wide)

// Tune screen layout (the list pages use the same positions). y offsets from the centre.
// One clean column (user, 2026-12-05: "bring things down, make time smaller, make it look clean"): the picture (or
// icon) in a 96 px slot, then the title, the artist, the time, the speed name, each right under the one before
// (layout_stack), and the auto-play button at the bottom. The list pages use the same slot and title position, so
// choosing a tune fades from one to the other without anything jumping.
#define PIC_Y             -74    // centre of the picture slot: 96 px picture -122..-26, its ring to -126
#define ICON_Y            PIC_Y  // the colour icon (56 px glyph) sits in the same slot when there is no picture
#define PIC_RING          4      // the ring round a picture: this far out, 2 px wide, in the tune's colour
#define TITLE_TOP         -8     // top of the title box (1 or 2 lines)
#define TITLE_W           280    // at most 2 lines; checked against the disc at boot (title_check_fit)
#define TITLE_SAFE_R      160    // no title corner further than this from the centre
#define GAP_ARTIST        2      // title -> artist (home) or sub line (list pages)
#define GAP_TIME          14     // -> time; shrinks (down to 4) when a long title + artist need the room
#define GAP_SUB           6      // time -> speed name
#define STACK_BOTTOM      116    // the speed name ends by here (the auto-play symbol starts at 120)
// Tune list pages: under the title the sub line (artist, "Now playing", "then <partner>", n speeds), then a paired
// tune's Single | Set, sized like the Audio output page's Jack | Bluetooth (rounded, so its corners stay in the disc).
#define SET_PILL_GAP      12
#define SET_PILL_W        250
#define SET_PILL_H        52

// Timeline ring: the whole tune round the edge, one segment per speed.
#define TL_GAP_D10        40     // 4 degrees between segments
#define TL_WIDTH          6
#define TL_TOUCH_IN       146    // touch band (px from the centre); the ring itself is at 170..176
#define TL_TOUCH_OUT      190

#define PAGE_H            BSP_LCD_H_RES   // tune list and picker: one page per tune, side by side (page width)
#define LIST_MOVING_MS    100    // the list moved this recently: a touch stops it rather than choosing a tune
#define LIST_KNOB_ANIM_MS 400    // knob: one page scroll, as long as LVGL's own page scroll took

#define COL_BG            lv_color_hex(0x000000)
#define COL_TEXT          lv_color_hex(0xF2F2F2)
#define COL_DIM           lv_color_hex(0x8C8C8C)
#define COL_HINT          lv_color_hex(0x5A5A5A)
#define COL_RING_BG       lv_color_hex(0x262626)
// Palette "Sea glass" (user's choice, 2026-12-03). Text on a button filled with one of these is black (COL_BG).
#define COL_ACCENT        lv_color_hex(0x5EE6C8)   // mint: list ring on tunes, Set button
#define COL_VOLUME        lv_color_hex(0xC792FF)   // lilac: "Volume n" while in volume mode
#define COL_SETTINGS      lv_color_hex(0xA0A8FF)   // periwinkle: menu pages (list ring, icons, Audio output page)
#define COL_BATT          lv_color_hex(0x6A6A6A)   // battery outline: subtle
#define COL_LOW           COL_ACCENT               // battery at 20 % or less (was amber)
#define COL_EMPTY         lv_color_hex(0xFF5A5F)

#if UI_FOLD_ACCENTS
#define SEP " - "
#else
#define SEP "  \xC2\xB7  "   // middle dot (Latin-1, in the generated font)
#endif

typedef struct {
    lv_coord_t title, artist, time, sub;   // centre y (from the screen centre) of each line of the column
} layout_t;

static lv_color_t speed_colour(uint8_t index, uint8_t count) { return lv_color_hex(speed_rgb(index, count)); }

// Touched only from the LVGL task (timers and event callbacks).
static lv_obj_t *s_scr, *s_title, *s_artist, *s_time, *s_sub, *s_icon, *s_pause, *s_pause_bg;
static lv_obj_t *s_pic, *s_pic_ring;   // home: the tune's picture and the thin ring round it (instead of s_icon)
static lv_obj_t *s_tl, *s_tl_seg[TUNE_INDEX_MAX_MARKERS];
static lv_obj_t *s_tl_notch[TUNE_INDEX_MAX_MARKERS];   // set: small dark nick where the partner takes over
static uint8_t s_tl_count;
static int32_t s_tl_a0[TUNE_INDEX_MAX_MARKERS], s_tl_a1[TUNE_INDEX_MAX_MARKERS];
static uint32_t s_tl_bounds[TUNE_INDEX_MAX_MARKERS + 1];
static int16_t s_tl_shown_end[TUNE_INDEX_MAX_MARKERS];
static lv_obj_t *s_batt, *s_batt_fill;
static battery_t s_battery;

static lv_obj_t *s_list, *s_col, *s_list_arc;
static lv_obj_t **s_rows;           // the real pages (the column also holds two copies: logic/list_wrap.h)
static player_tune_brief_t *s_briefs;
static bool *s_list_set;            // per tune: Set chosen on its page (only for tunes with a partner)
static int32_t s_list_playing;      // row of the tune playing when the list was opened (-1: another library)
static uint16_t s_list_first;       // the list shows one library: row r is tune s_list_first + r
static int32_t s_list_lib = -1;     // the library the pages were built for (-1: none yet)
// One row per tune (Shuffle is an auto-play mode on the home screen since 2026-12-05).
static uint16_t s_tune_rows;
#define MENU_ROWS    0u
static uint16_t s_row_count;
static int32_t s_spot_row = -1;     // page the list ring was last drawn for
static bool s_list_open;
static uint32_t s_list_input_ms;
static int32_t s_list_sel;          // row the list is at (or is animating to)
static uint32_t s_list_scroll_ms;   // last time the list moved (flick, snap or knob)
static bool s_list_knob_target;     // the knob is animating the list to s_list_sel; don't overwrite it half-way
static int32_t s_list_pos;          // knob: unwrapped position in px (row r at r * PAGE_H; goes past the ends)
static int32_t s_list_target;       // knob: unwrapped row it is animating to
static bool s_press_while_moving;   // this touch landed on a moving list: it stops it, it doesn't choose

static lv_obj_t *s_spk, *s_spk_main, *s_spk_scan;              // Audio output page and its two views
static lv_obj_t *s_spk_seg[2], *s_spk_note, *s_spk_jack;         // main view: Jack | Bluetooth, link down, jack info
static lv_obj_t *s_spk_devs, *s_spk_dev_rows[CHIP_LINK_KNOWN_MAX];   // main view: remembered devices
static chip_link_device_t s_spk_dev[CHIP_LINK_KNOWN_MAX];
static uint32_t s_spk_dev_n;
static lv_obj_t *s_spk_hdr, *s_spk_results, *s_spk_rows[CHIP_LINK_SCAN_MAX], *s_spk_again;   // search view
static chip_link_device_t s_spk_found[CHIP_LINK_SCAN_MAX];
static uint32_t s_spk_found_n;
static bool s_spk_open, s_spk_scan_view;
static int s_spk_on_wanted = -1;    // Jack/Bluetooth tapped: show this until the ESP32 confirms (or SPK_PENDING_MS)
static uint32_t s_spk_on_ms;
static chip_link_device_t s_spk_pick;   // device tapped, until the ESP32 reports it in use (s_spk_pick_ms != 0)
static uint32_t s_spk_pick_ms;
static int32_t s_spk_knob_row;      // row the knob scrolled the visible list to
static swipe_back_t s_swipe;
static lv_obj_t *s_swipe_layer;     // what a swipe moves: the page, or the search view

static knob_seek_t s_seek;
static volume_mode_t s_vol_mode;
static tap_detector_t s_taps;
static resume_saver_t s_saver;
static int32_t s_volume;
static bool s_volume_dirty;
static uint32_t s_volume_changed_ms;
static touch_gesture_t s_tg;         // home screen touches (logic/touch_gesture.h)
static bool s_tg_skip;              // the touch now held began on another page: ignore it until released
static swipe_back_t s_page_swipe;   // tune list, settings: swipe right to go back
static uint8_t s_start_speed = SPEED_PREF_DEFAULT, s_knob_mode, s_bright = BRIGHT_DEFAULT;   // settings (NVS)
static screen_state_t s_screen;     // backlight: on, dimmed or dark (logic/screen.h)
static uint32_t s_input_ms;         // last touch or knob click
static bool s_on_usb = true;        // until the first battery reading: never dark
static bool s_refresh_all = true;   // ui_refresh redraws everything (boot, and waking from dark)
static uint8_t s_autoplay;          // auto-play mode (NVS), the button at the bottom of the home screen
static lv_obj_t *s_auto_btn, *s_auto_icon;
static lv_obj_t *s_auto_name, *s_auto_what;   // after a tap, in place of the time and speed: the mode, what plays
static uint32_t s_auto_changed_ms;  // ... for AUTO_HINT_MS
#define AUTO_HINT_MS 2500
#define AUTO_BTN_Y   134            // bottom of the column: symbol 124..144
#define AUTO_TOUCH_Y 140            // its touch area: 104 x 56, 112..168 (taps land a little below the symbol; this
#define AUTO_BTN_W   104            // area wins over the ring's band there, 2026-12-05 log)
#define AUTO_BTN_H   56
static player_status_t s_shown;
static bool s_revealed;
static uint32_t s_start_ms;

static void text_for_font(char *dst, size_t n, const char *utf8)
{
#if UI_FOLD_ACCENTS
    text_fold_ascii(dst, n, utf8);
#else
    strlcpy(dst, utf8, n);
#endif
}

static lv_obj_t *plain(lv_obj_t *parent)   // an lv_obj with no theme styling, not clickable or scrollable
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color, lv_coord_t y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

// A thin rounded line drawn with lv_line (no font glyph needed). `pts` must stay valid: LVGL keeps the pointer.
static lv_obj_t *line(lv_obj_t *parent, const lv_point_t *pts, uint16_t n, lv_coord_t width, lv_color_t color,
                      lv_align_t align, lv_coord_t x, lv_coord_t y)
{
    lv_obj_t *l = lv_line_create(parent);
    lv_line_set_points(l, pts, n);
    lv_obj_set_style_line_width(l, width, 0);
    lv_obj_set_style_line_rounded(l, true, 0);
    lv_obj_set_style_line_color(l, color, 0);
    lv_obj_align(l, align, x, y);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}

static void anim_opa_cb(void *obj, int32_t v) { lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0); }
static void anim_x_cb(void *obj, int32_t v) { lv_obj_set_x((lv_obj_t *)obj, (lv_coord_t)v); }
static void hide_when_done(lv_anim_t *a) { lv_obj_add_flag((lv_obj_t *)a->var, LV_OBJ_FLAG_HIDDEN); }

static void anim_y_cb(void *obj, int32_t v) { lv_obj_set_y((lv_obj_t *)obj, (lv_coord_t)v); }

// Slide a full-screen layer in (or back out), fading: from the right, or (from_top) down from above / (from_bottom)
// up from below, following the swipe that opened it.
typedef enum { FROM_RIGHT, FROM_TOP, FROM_BOTTOM } slide_from_t;
static void slide_from(lv_obj_t *layer, bool in, slide_from_t from)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, layer);
    lv_anim_set_time(&a, in ? 200 : 160);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, anim_opa_cb);
    lv_anim_set_values(&a, in ? LV_OPA_TRANSP : LV_OPA_COVER, in ? LV_OPA_COVER : LV_OPA_TRANSP);
    if (!in) {
        lv_anim_set_ready_cb(&a, hide_when_done);
    }
    lv_anim_start(&a);
    lv_coord_t d = from == FROM_TOP ? -60 : 60;
    lv_anim_set_exec_cb(&a, from == FROM_RIGHT ? anim_x_cb : anim_y_cb);
    lv_anim_set_values(&a, in ? d : 0, in ? 0 : d);
    lv_anim_set_ready_cb(&a, NULL);
    lv_anim_start(&a);
}

static void slide(lv_obj_t *layer, bool in) { slide_from(layer, in, FROM_RIGHT); }

// ---- Audio output page ----------------------------------------------------------------------------------------
// A settings page (menu colour), opened from the tune list ("Audio output"). Main view, top to bottom: Back; a two-way
// choice Jack | Bluetooth; then for Jack one line and an arrow at the edge pointing to the board's jack, for
// Bluetooth the remembered devices (tap one to play on it; the one in use shows its state) and "+ Add device".
// Add device opens the search view: Back, heading, a ~10 s search for devices in pairing mode, tap one to use it,
// "Search again". Back (the button, or a swipe right: the view follows the finger, logic/swipe_back.h) goes search
// view -> main view -> closed. The knob scrolls the visible list one row per click. Touch targets >= 52 px.
#define SPK_ROW_W       260
#define SPK_ROW_H       56
#define SPK_PITCH       (SPK_ROW_H + 8)   // row + gap: the knob scrolls by this
#define SPK_PENDING_MS  1500              // Jack/Bluetooth tapped: show it until the ESP32 confirms, at most this
#define SPK_PICK_MS     12000             // device tapped: "Connecting..." on it until the ESP32 switches, at most this
#define JACK_ANGLE_DEG  148               // where the 3.5 mm jack is, clockwise from 12 o'clock (user: bottom right,
                                          // beside the USB-C connector). Tuned by eye on 2026-12-03: 135 -> 142 ->
                                          // 146 (user: points at the jack) -> 148 (user: "another 2 degrees")

static void spk_name_text(const chip_link_device_t *d, char *out, size_t n)
{
    if (d->name[0]) {
        text_for_font(out, n, d->name);
    } else {
        snprintf(out, n, "Device %02X:%02X:%02X", d->addr[3], d->addr[4], d->addr[5]);   // it sent no name
    }
}

static bool spk_same(const chip_link_device_t *a, const chip_link_device_t *b)
{
    return memcmp(a->addr, b->addr, 6) == 0;
}

// State of the device in use (Bluetooth on, one chosen), for its row and the list's sub line.
static const char *spk_state_text(const esp32_speaker_info_t *in)
{
    if (in->speaker == CHIP_LINK_SPEAKER_STREAMING) {
        return "Playing";
    }
    if (in->speaker == CHIP_LINK_SPEAKER_CONNECTED) {
        return "Starting...";
    }
    return (in->flags & CHIP_LINK_FLAG_CONNECTING) ? "Connecting..." : "Not connected";
}

// Bluetooth chosen: what the ESP32 reports, or what was just tapped until it confirms (or SPK_PENDING_MS).
static bool spk_bt_shown(const esp32_speaker_info_t *in)
{
    bool on = in->link_up && (in->flags & CHIP_LINK_FLAG_ON);
    if (s_spk_on_wanted >= 0) {
        if ((int)on == s_spk_on_wanted || lv_tick_get() - s_spk_on_ms > SPK_PENDING_MS) {
            s_spk_on_wanted = -1;
        } else {
            on = s_spk_on_wanted;
        }
    }
    return on;
}

static void spk_show_view(bool scan)
{
    s_spk_scan_view = scan;
    s_spk_knob_row = 0;
    lv_obj_set_x(s_spk_scan, 0);
    if (scan) {
        lv_obj_add_flag(s_spk_main, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_spk_scan, LV_OBJ_FLAG_HIDDEN);
        lv_obj_scroll_to_y(s_spk_results, 0, LV_ANIM_OFF);
    } else {
        lv_obj_clear_flag(s_spk_main, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_spk_scan, LV_OBJ_FLAG_HIDDEN);
    }
}

static void spk_seg_style(lv_obj_t *half, bool selected)
{
    lv_obj_set_style_bg_opa(half, selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(half, 0), selected ? COL_BG : COL_TEXT, 0);
}

static void spk_show(lv_obj_t *o, bool shown)
{
    if (shown) {
        lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
}

// The remembered devices to show: the ESP32's list, with a device just tapped put first until the ESP32 has it.
static uint32_t spk_devices(chip_link_device_t *out, const esp32_speaker_info_t *in)
{
    uint32_t n = esp32_link_known(out);
    if (s_spk_pick_ms) {
        bool switched = in->have_current && spk_same(&in->current, &s_spk_pick);
        if (switched || lv_tick_get() - s_spk_pick_ms > SPK_PICK_MS) {
            s_spk_pick_ms = 0;
        } else {
            n = chip_link_known_use(out, n, CHIP_LINK_KNOWN_MAX, &s_spk_pick);
        }
    }
    return n;
}

static void spk_refresh(void)
{
    esp32_speaker_info_t in;
    esp32_link_speaker_info(&in);
    char name[CHIP_LINK_NAME_MAX + 24];
    bool bt = spk_bt_shown(&in);
    spk_seg_style(s_spk_seg[0], !bt);
    spk_seg_style(s_spk_seg[1], bt);
    spk_show(s_spk_note, !in.link_up);
    spk_show(s_spk_jack, in.link_up && !bt);
    spk_show(s_spk_devs, in.link_up && bt);
    if (in.link_up && bt) {
        s_spk_dev_n = spk_devices(s_spk_dev, &in);
        bool in_use_known = (in.flags & CHIP_LINK_FLAG_HAS_SPEAKER) && in.have_current;
        for (uint32_t i = 0; i < CHIP_LINK_KNOWN_MAX; i++) {
            lv_obj_t *row = s_spk_dev_rows[i];
            if (i >= s_spk_dev_n) {
                lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            lv_obj_clear_flag(row, LV_OBJ_FLAG_HIDDEN);
            spk_name_text(&s_spk_dev[i], name, sizeof name);
            lv_label_set_text(lv_obj_get_child(row, 0), name);
            const char *state = "";
            if (s_spk_pick_ms) {
                state = spk_same(&s_spk_dev[i], &s_spk_pick) ? "Connecting..." : "";
            } else if (in_use_known && spk_same(&s_spk_dev[i], &in.current)) {
                state = spk_state_text(&in);
            }
            lv_obj_t *st = lv_obj_get_child(row, 1);
            lv_label_set_text(st, state);
            lv_obj_set_style_text_color(st, strcmp(state, "Playing") == 0 ? COL_SETTINGS : COL_DIM, 0);
        }
    }
    if (!s_spk_scan_view) {
        return;
    }
    bool done;
    uint32_t n = esp32_link_scan_results(s_spk_found, CHIP_LINK_SCAN_MAX, &done);
    for (uint32_t i = 0; i < CHIP_LINK_SCAN_MAX; i++) {
        if (i < n) {
            spk_name_text(&s_spk_found[i], name, sizeof name);
            lv_label_set_text(lv_obj_get_child(s_spk_rows[i], 0), name);
        }
        spk_show(s_spk_rows[i], i < n);
    }
    s_spk_found_n = n;
    spk_show(s_spk_again, done);
    lv_label_set_text(s_spk_hdr, !done ? "Searching..." : n ? "Tap a device" : "None found");
}

static void spk_close(const char *why)
{
    if (!s_spk_open) {
        return;
    }
    s_spk_open = false;
    slide(s_spk, false);
    ESP_LOGI(TAG, "audio output page closed (%s)", why);
}

static void spk_open(void)
{
    spk_show_view(false);
    lv_obj_scroll_to_y(s_spk_devs, 0, LV_ANIM_OFF);
    swipe_back_init(&s_swipe);
    spk_refresh();
    lv_obj_set_x(s_spk, 0);
    lv_obj_clear_flag(s_spk, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_spk);
    slide(s_spk, true);
    s_spk_open = true;
    ESP_LOGI(TAG, "audio output page open");
}

// Back one level: search view -> main view -> closed.
static void spk_back(const char *how)
{
    if (s_spk_scan_view) {
        spk_show_view(false);
        spk_refresh();
        ESP_LOGI(TAG, "audio output: back to the main view (%s)", how);
    } else {
        spk_close(how);
    }
}

// Buttons and rows act on a tap (LVGL sends no click after a drag that scrolled, or once a swipe took the touch).
static bool spk_tapped(lv_event_t *e)
{
    return lv_event_get_code(e) == LV_EVENT_CLICKED && s_spk_open;
}

static void spk_back_event(lv_event_t *e)
{
    if (spk_tapped(e)) {
        spk_back("button");
    }
}

static void spk_seg_event(lv_event_t *e)
{
    if (!spk_tapped(e)) {
        return;
    }
    esp32_speaker_info_t in;
    esp32_link_speaker_info(&in);
    bool bt = lv_event_get_user_data(e) != NULL;
    if (!in.link_up || bt == spk_bt_shown(&in)) {
        return;
    }
    esp32_link_speaker_set_on(bt);
    s_spk_on_wanted = bt;
    s_spk_on_ms = lv_tick_get();
    s_spk_knob_row = 0;
    lv_obj_scroll_to_y(s_spk_devs, 0, LV_ANIM_OFF);
    spk_refresh();
    ESP_LOGI(TAG, "audio output: %s", bt ? "Bluetooth" : "jack");
}

static void spk_pick(const chip_link_device_t *d, const char *from)
{
    esp32_link_choose(d);
    s_spk_pick = *d;
    s_spk_pick_ms = lv_tick_get();
    s_spk_on_wanted = 1;
    s_spk_on_ms = lv_tick_get();
    ESP_LOGI(TAG, "audio output: \"%s\" (%s)", d->name, from);
}

static void spk_dev_event(lv_event_t *e)
{
    if (!spk_tapped(e)) {
        return;
    }
    uint32_t i = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    if (i < s_spk_dev_n) {
        spk_pick(&s_spk_dev[i], "remembered");
        spk_refresh();
    }
}

static void spk_search(const char *why)
{
    esp32_link_scan();
    spk_show_view(true);
    spk_refresh();
    ESP_LOGI(TAG, "audio output: searching (%s)", why);
}

static void spk_add_event(lv_event_t *e)
{
    if (spk_tapped(e)) {
        spk_search("add device");
    }
}

static void spk_again_event(lv_event_t *e)
{
    if (spk_tapped(e)) {
        spk_search("search again");
    }
}

static void spk_row_event(lv_event_t *e)
{
    if (!spk_tapped(e)) {
        return;
    }
    uint32_t i = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    if (i < s_spk_found_n) {
        spk_pick(&s_spk_found[i], "found");
        spk_show_view(false);
        lv_obj_scroll_to_y(s_spk_devs, 0, LV_ANIM_OFF);
        spk_refresh();
    }
}

// Knob: scroll the visible list one row per click.
static void spk_knob(int32_t delta)
{
    lv_obj_t *list = s_spk_scan_view ? s_spk_results : s_spk_devs;
    if (lv_obj_has_flag(list, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    int32_t max_rows = (lv_obj_get_scroll_y(list) + lv_obj_get_scroll_bottom(list)) / SPK_PITCH;
    int32_t row = s_spk_knob_row + delta;
    s_spk_knob_row = row < 0 ? 0 : row > max_rows ? max_rows : row;
    lv_obj_scroll_to_y(list, s_spk_knob_row * SPK_PITCH, LV_ANIM_ON);
}

// ---- swipe right to go back: the view being left follows the finger ----
static void spk_swipe_done(lv_anim_t *a)
{
    lv_obj_t *layer = (lv_obj_t *)a->var;
    if (layer == s_spk) {          // closed: reset it for next time
        lv_obj_add_flag(s_spk, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_x(s_spk, 0);
    } else if (s_spk_scan_view) {  // the search view sprang back: hide the main view behind it again
        lv_obj_add_flag(s_spk_main, LV_OBJ_FLAG_HIDDEN);
    } else {                       // the search view went: reset it
        lv_obj_add_flag(s_spk_scan, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_x(s_spk_scan, 0);
    }
}

static void spk_swipe_anim(lv_obj_t *layer, lv_coord_t to)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, layer);
    lv_anim_set_time(&a, 180);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, anim_x_cb);
    lv_anim_set_values(&a, lv_obj_get_x_aligned(layer), to);
    lv_anim_set_ready_cb(&a, spk_swipe_done);
    lv_anim_start(&a);
}

static void spk_swipe_poll(uint32_t now)
{
    lv_indev_t *indev = lv_indev_get_next(NULL);   // the touch panel (the knob is not an LVGL input)
    if (!indev) {
        return;
    }
    bool pressed = indev->proc.state == LV_INDEV_STATE_PRESSED;
    lv_point_t p = indev->proc.types.pointer.act_point;
    switch (swipe_back_update(&s_swipe, pressed, p.x, p.y, now)) {
    case SWIPE_BACK_STARTED:
        lv_indev_wait_release(indev);   // this touch is a swipe now: no tap, no scroll
        s_swipe_layer = s_spk_scan_view ? s_spk_scan : s_spk;
        lv_anim_del(s_swipe_layer, NULL);
        lv_obj_set_style_opa(s_swipe_layer, LV_OPA_COVER, 0);
        if (s_spk_scan_view) {
            lv_obj_clear_flag(s_spk_main, LV_OBJ_FLAG_HIDDEN);   // what Back goes to shows underneath
        }
        lv_obj_set_x(s_swipe_layer, (lv_coord_t)s_swipe.offset);
        break;
    case SWIPE_BACK_DRAGGING:
        lv_obj_set_x(s_swipe_layer, (lv_coord_t)s_swipe.offset);
        break;
    case SWIPE_BACK_GO:
        if (s_swipe_layer == s_spk) {
            s_spk_open = false;
            ESP_LOGI(TAG, "audio output page closed (swipe)");
        } else {
            s_spk_scan_view = false;
            s_spk_knob_row = 0;
            spk_refresh();
            ESP_LOGI(TAG, "audio output: back to the main view (swipe)");
        }
        spk_swipe_anim(s_swipe_layer, BSP_LCD_H_RES);
        break;
    case SWIPE_BACK_CANCEL:
        spk_swipe_anim(s_swipe_layer, 0);
        break;
    case SWIPE_BACK_IDLE:
        break;
    }
}

// ---- building ----
// A rounded, tappable box (grey; filled = solid menu colour).
static lv_obj_t *spk_box(lv_obj_t *parent, lv_coord_t w, lv_coord_t h, bool filled, lv_event_cb_t cb, void *arg)
{
    lv_obj_t *b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, w, h);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(b, h / 2, 0);
    lv_obj_set_style_bg_color(b, filled ? COL_SETTINGS : COL_RING_BG, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_opa(b, LV_OPA_50, LV_STATE_PRESSED);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, arg);
    return b;
}

static lv_obj_t *spk_box_label(lv_obj_t *box, const char *text, lv_color_t c)
{
    lv_obj_t *l = lv_label_create(box);
    lv_obj_set_style_text_font(l, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l, c, 0);
    lv_obj_set_width(l, lv_obj_get_style_width(box, 0) - 32);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return l;
}

// Full-screen black view inside the page (opaque: the search view covers the main view while it is dragged).
static lv_obj_t *spk_view(void)
{
    lv_obj_t *v = plain(s_spk);
    lv_obj_set_size(v, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_center(v);
    lv_obj_set_style_radius(v, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(v, COL_BG, 0);
    lv_obj_set_style_bg_opa(v, LV_OPA_COVER, 0);
    return v;
}

// A vertically scrolling column of rows (the knob scrolls it too). Rows scroll up out of the narrow bottom.
static lv_obj_t *spk_list(lv_obj_t *view, lv_coord_t y, lv_coord_t h)
{
    lv_obj_t *l = lv_obj_create(view);
    lv_obj_remove_style_all(l);
    lv_obj_set_size(l, SPK_ROW_W + 4, h);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    lv_obj_set_flex_flow(l, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(l, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(l, SPK_PITCH - SPK_ROW_H, 0);
    lv_obj_set_style_pad_bottom(l, 60, 0);   // the last row can scroll up into the wide part
    lv_obj_set_scroll_dir(l, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(l, LV_SCROLLBAR_MODE_OFF);
    return l;
}

// An outlined row in the menu colour ("+ Add device", "Search again").
static lv_obj_t *spk_action_row(lv_obj_t *list, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *r = spk_box(list, SPK_ROW_W, SPK_ROW_H, false, cb, NULL);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(r, 2, 0);
    lv_obj_set_style_border_color(r, COL_SETTINGS, 0);
    lv_obj_set_style_border_opa(r, LV_OPA_COVER, 0);
    spk_box_label(r, text, COL_SETTINGS);
    return r;
}

// "< Back": the chevron is drawn (the generated text font has no arrow symbol, tools/gen_fonts.sh).
static const lv_point_t k_chevron[] = {{8, 0}, {0, 8}, {8, 16}};

static void spk_back_button(lv_obj_t *view)
{
    lv_obj_t *b = spk_box(view, 136, 52, false, spk_back_event, NULL);   // top: the circle is ~200 px wide here
    lv_obj_align(b, LV_ALIGN_CENTER, 0, -128);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(l, COL_TEXT, 0);
    lv_label_set_text(l, "Back");
    lv_obj_align(l, LV_ALIGN_CENTER, 10, 0);
    line(b, k_chevron, 3, 3, COL_TEXT, LV_ALIGN_CENTER, -30, 0);
}

// Arrow near the edge at JACK_ANGLE_DEG, pointing outwards at the jack (points in view coordinates).
static lv_point_t k_jack_shaft[2], k_jack_head[3];

static void spk_jack_arrow(lv_obj_t *parent)
{
    double a = JACK_ANGLE_DEG * M_PI / 180.0, ux = sin(a), uy = -cos(a);   // outward unit vector (y down)
    const double cx = BSP_LCD_H_RES / 2.0, cy = BSP_LCD_V_RES / 2.0, r0 = 108, r1 = 152, head = 18, spread = 0.6;
    lv_coord_t tx = (lv_coord_t)(cx + ux * r1), ty = (lv_coord_t)(cy + uy * r1);
    k_jack_shaft[0] = (lv_point_t){(lv_coord_t)(cx + ux * r0), (lv_coord_t)(cy + uy * r0)};
    k_jack_shaft[1] = (lv_point_t){tx, ty};
    for (int s = 0; s < 2; s++) {   // the two sides of the head, swept back from the tip
        double b = a + M_PI + (s ? spread : -spread);
        k_jack_head[s ? 2 : 0] = (lv_point_t){(lv_coord_t)(tx + sin(b) * head), (lv_coord_t)(ty - cos(b) * head)};
    }
    k_jack_head[1] = (lv_point_t){tx, ty};
    line(parent, k_jack_shaft, 2, 5, COL_SETTINGS, LV_ALIGN_TOP_LEFT, 0, 0);
    line(parent, k_jack_head, 3, 5, COL_SETTINGS, LV_ALIGN_TOP_LEFT, 0, 0);
}

static lv_obj_t *spk_dev_row(lv_obj_t *list, uint32_t i)
{
    lv_obj_t *r = spk_box(list, SPK_ROW_W, SPK_ROW_H, false, spk_dev_event, (void *)(uintptr_t)i);
    lv_obj_t *name = lv_label_create(r);   // child 0
    lv_obj_set_style_text_font(name, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(name, COL_TEXT, 0);
    lv_obj_set_width(name, 130);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_label_set_text(name, "");
    lv_obj_align(name, LV_ALIGN_LEFT_MID, 22, 0);
    lv_obj_t *st = lv_label_create(r);     // child 1
    lv_obj_set_style_text_font(st, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(st, COL_DIM, 0);
    lv_label_set_text(st, "");
    lv_obj_align(st, LV_ALIGN_RIGHT_MID, -20, 0);
    lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
    return r;
}

static void spk_build(void)
{
    s_spk = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_spk);
    lv_obj_set_size(s_spk, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_clear_flag(s_spk, LV_OBJ_FLAG_SCROLLABLE);

    // Main view: Back / [ Jack | Bluetooth ] / jack line + arrow, or the devices and "+ Add device"
    s_spk_main = spk_view();
    spk_back_button(s_spk_main);
    lv_obj_t *seg = plain(s_spk_main);
    lv_obj_set_size(seg, 284, 60);
    lv_obj_align(seg, LV_ALIGN_CENTER, 0, -58);
    lv_obj_set_style_radius(seg, 30, 0);
    lv_obj_set_style_bg_color(seg, COL_RING_BG, 0);
    lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
    for (int i = 0; i < 2; i++) {
        lv_obj_t *half = spk_box(seg, 138, 52, true, spk_seg_event, (void *)(uintptr_t)i);
        lv_obj_align(half, i ? LV_ALIGN_RIGHT_MID : LV_ALIGN_LEFT_MID, i ? -4 : 4, 0);
        spk_box_label(half, i ? "Bluetooth" : "Jack", COL_TEXT);
        s_spk_seg[i] = half;
    }
    s_spk_note = label(s_spk_main, UI_FONT_SMALL, COL_DIM, 20);
    lv_label_set_text(s_spk_note, "Bluetooth not available");

    s_spk_jack = plain(s_spk_main);
    lv_obj_set_size(s_spk_jack, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_center(s_spk_jack);
    lv_label_set_text(label(s_spk_jack, UI_FONT_TEXT, COL_TEXT, 8), "Headphone jack");
    lv_label_set_text(label(s_spk_jack, UI_FONT_SMALL, COL_DIM, 36), "plug in at the arrow");
    spk_jack_arrow(s_spk_jack);

    s_spk_devs = spk_list(s_spk_main, 76, 176);   // -12..164
    for (uint32_t i = 0; i < CHIP_LINK_KNOWN_MAX; i++) {
        s_spk_dev_rows[i] = spk_dev_row(s_spk_devs, i);
    }
    spk_action_row(s_spk_devs, "+  Add device", spk_add_event);

    // Search view: Back / heading / hint / devices found, then "Search again"
    s_spk_scan = spk_view();
    spk_back_button(s_spk_scan);
    s_spk_hdr = label(s_spk_scan, UI_FONT_TEXT, COL_TEXT, -76);
    lv_label_set_text(label(s_spk_scan, UI_FONT_SMALL, COL_HINT, -50), "Put the device in pairing mode");
    s_spk_results = spk_list(s_spk_scan, 72, 190);   // -23..167
    for (uint32_t i = 0; i < CHIP_LINK_SCAN_MAX; i++) {
        lv_obj_t *r = spk_box(s_spk_results, SPK_ROW_W, SPK_ROW_H, false, spk_row_event, (void *)(uintptr_t)i);
        spk_box_label(r, "", COL_TEXT);
        lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
        s_spk_rows[i] = r;
    }
    s_spk_again = spk_action_row(s_spk_results, "Search again", spk_again_event);

    spk_show_view(false);
    lv_obj_add_flag(s_spk, LV_OBJ_FLAG_HIDDEN);
}

// ---- Settings page ----------------------------------------------------------------------------------------------
// Swipe up from home. Menu colour, like the Audio output page. Rows (tap: open it / next value): Audio output (opens
// its page on top), Start speed, Turn knob, Brightness, then Storage (read-only) and a footer with the space in MB
// and the firmware version. The knob scrolls the rows; swipe right goes back; it closes after LIST_IDLE_MS untouched.
enum { SET_AUDIO, SET_SPEED, SET_KNOB, SET_BRIGHT, SET_STORAGE, SET_ROWS };
static lv_obj_t *s_set, *s_set_list, *s_set_val[SET_ROWS], *s_set_foot;
static bool s_set_open;
static uint32_t s_set_input_ms;
static int32_t s_set_knob_row;

static void set_refresh(void)
{
    esp32_speaker_info_t in;
    esp32_link_speaker_info(&in);
    char name[CHIP_LINK_NAME_MAX + 24];
    if (!in.link_up || !(in.flags & CHIP_LINK_FLAG_ON)) {
        lv_label_set_text(s_set_val[SET_AUDIO], "Jack");
    } else if ((in.flags & CHIP_LINK_FLAG_HAS_SPEAKER) && in.have_current) {
        spk_name_text(&in.current, name, sizeof name);
        lv_label_set_text(s_set_val[SET_AUDIO], name);
    } else {
        lv_label_set_text(s_set_val[SET_AUDIO], "Bluetooth");
    }
    lv_label_set_text(s_set_val[SET_SPEED], speed_pref_name(s_start_speed));
    lv_label_set_text(s_set_val[SET_KNOB], s_knob_mode == KNOB_TURN_VOLUME ? "Volume" : "Seek");
    lv_label_set_text_fmt(s_set_val[SET_BRIGHT], "%u %%", (unsigned)bright_percent(s_bright));
}

// Storage used and the footer: measured each time the page opens (the volume is read-only, so it can't change
// while the board runs, but it is cheap).
static void set_storage(void)
{
    uint64_t used, cap;
    const esp_app_desc_t *app = esp_app_get_description();
    if (!bsp_storage_usage(&used, &cap)) {
        lv_label_set_text(s_set_val[SET_STORAGE], "-");
        lv_label_set_text_fmt(s_set_foot, "No tunes" SEP "firmware %s", app->version);
        return;
    }
    bool sd = bsp_storage_source() == BSP_STORAGE_SD;
    uint64_t usable = storage_usable_bytes(sd, cap);
    unsigned pct = storage_used_percent(used, usable);
    lv_label_set_text_fmt(s_set_val[SET_STORAGE], "%u %%", pct);
    lv_label_set_text_fmt(s_set_foot, "%u of %u MB on the %s" SEP "firmware %s", (unsigned)(used >> 20),
                          (unsigned)(usable >> 20), sd ? "SD card" : "board", app->version);
    ESP_LOGI(TAG, "storage: %u of %u MB used (%u %%; %s, %u MB)", (unsigned)(used >> 20), (unsigned)(usable >> 20),
             pct, sd ? "SD card" : "flash partition", (unsigned)(cap >> 20));
}

static void set_close(const char *why)
{
    if (!s_set_open) {
        return;
    }
    s_set_open = false;
    slide_from(s_set, false, FROM_BOTTOM);
    ESP_LOGI(TAG, "settings closed (%s)", why);
}

static void set_open(void)
{
    s_set_knob_row = 0;
    lv_obj_scroll_to_y(s_set_list, 0, LV_ANIM_OFF);
    set_refresh();
    set_storage();
    swipe_back_init_dir(&s_page_swipe, SWIPE_BACK_DOWN);   // it came up from below: back is down
    lv_obj_set_pos(s_set, 0, 0);
    lv_obj_clear_flag(s_set, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_set);
    slide_from(s_set, true, FROM_BOTTOM);
    s_set_open = true;
    s_set_input_ms = lv_tick_get();
    ESP_LOGI(TAG, "settings open");
}

static void set_row_event(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || !s_set_open || s_spk_open) {
        return;
    }
    s_set_input_ms = lv_tick_get();
    switch ((int)(uintptr_t)lv_event_get_user_data(e)) {
    case SET_AUDIO:
        spk_open();
        return;
    case SET_SPEED:
        s_start_speed = (uint8_t)((s_start_speed + 1u) % SPEED_PREF_COUNT);
        settings_save_u8(SETTING_DEF_SPEED, s_start_speed);
        player_task_set_start_speed(s_start_speed);
        ESP_LOGI(TAG, "start speed: %s", speed_pref_name(s_start_speed));
        break;
    case SET_KNOB:
        s_knob_mode = (uint8_t)((s_knob_mode + 1u) % KNOB_MODE_COUNT);
        settings_save_u8(SETTING_KNOB_MODE, s_knob_mode);
        ESP_LOGI(TAG, "knob: turn = %s", s_knob_mode == KNOB_TURN_VOLUME ? "volume, hold = seek" : "seek, hold = volume");
        break;
    case SET_BRIGHT:
        s_bright = (uint8_t)((s_bright + 1u) % BRIGHT_LEVELS);
        settings_save_u8(SETTING_BRIGHT, s_bright);
        bsp_backlight_set(bright_duty(s_bright));
        ESP_LOGI(TAG, "brightness %u %%", (unsigned)bright_percent(s_bright));
        break;
    default:
        return;
    }
    set_refresh();
}

static void set_knob(int32_t delta)
{
    int32_t max_rows = (lv_obj_get_scroll_y(s_set_list) + lv_obj_get_scroll_bottom(s_set_list)) / SPK_PITCH;
    int32_t row = s_set_knob_row + delta;
    s_set_knob_row = row < 0 ? 0 : row > max_rows ? max_rows : row;
    lv_obj_scroll_to_y(s_set_list, s_set_knob_row * SPK_PITCH, LV_ANIM_ON);
}

// A row: its name on the left, its value on the right (in the menu colour: what a tap changes).
static lv_obj_t *set_row(lv_obj_t *list, int id, const char *name)
{
    lv_obj_t *r = spk_box(list, SPK_ROW_W, SPK_ROW_H, false, set_row_event, (void *)(uintptr_t)id);
    if (id == SET_STORAGE) {
        lv_obj_clear_flag(r, LV_OBJ_FLAG_CLICKABLE);   // information only
    }
    lv_obj_t *n = lv_label_create(r);
    lv_obj_set_style_text_font(n, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(n, COL_TEXT, 0);
    lv_label_set_text(n, name);
    lv_obj_align(n, LV_ALIGN_LEFT_MID, 22, 0);
    lv_obj_t *v = lv_label_create(r);
    lv_obj_set_style_text_font(v, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(v, id == SET_STORAGE ? COL_DIM : COL_SETTINGS, 0);
    lv_obj_set_width(v, 100);
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(v, "");
    lv_obj_align(v, LV_ALIGN_RIGHT_MID, -20, 0);
    s_set_val[id] = v;
    return r;
}

static void set_build(void)
{
    s_set = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_set);
    lv_obj_set_size(s_set, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_radius(s_set, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_set, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_set, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_set, LV_OBJ_FLAG_SCROLLABLE);
    lv_label_set_text(label(s_set, UI_FONT_TEXT, COL_SETTINGS, -132), "Settings");
    s_set_list = lv_obj_create(s_set);   // like spk_list, but on this page: -104..170, scrolls up out of the bottom
    lv_obj_remove_style_all(s_set_list);
    lv_obj_set_size(s_set_list, SPK_ROW_W + 4, 274);
    lv_obj_align(s_set_list, LV_ALIGN_CENTER, 0, 33);
    lv_obj_set_flex_flow(s_set_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_set_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_set_list, SPK_PITCH - SPK_ROW_H, 0);
    lv_obj_set_style_pad_bottom(s_set_list, 90, 0);   // the last rows can scroll up into the wide part
    lv_obj_set_scroll_dir(s_set_list, LV_DIR_VER);
    lv_obj_clear_flag(s_set_list, LV_OBJ_FLAG_SCROLL_ELASTIC);   // at the top, a pull down is "back", not a bounce
    lv_obj_set_scrollbar_mode(s_set_list, LV_SCROLLBAR_MODE_OFF);
    set_row(s_set_list, SET_AUDIO, "Audio");
    set_row(s_set_list, SET_SPEED, "Start speed");
    set_row(s_set_list, SET_KNOB, "Turn knob");
    set_row(s_set_list, SET_BRIGHT, "Brightness");
    set_row(s_set_list, SET_STORAGE, "Storage");
    s_set_foot = lv_label_create(s_set_list);
    lv_obj_set_style_text_font(s_set_foot, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_set_foot, COL_HINT, 0);
    lv_obj_set_width(s_set_foot, SPK_ROW_W);
    lv_label_set_long_mode(s_set_foot, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_set_foot, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_set_foot, "");
    lv_obj_add_flag(s_set, LV_OBJ_FLAG_HIDDEN);
}

// ---- tune pictures --------------------------------------------------------------------------------------------
// INDEX.BIN v5 can name a picture per tune: an LVGL "true colour" image file made by sync-tunes (round, on black,
// RGB565 byte-swapped as LV_COLOR_16_SWAP wants). It is read whole into PSRAM when first shown and kept in a small
// cache: the home screen's tune and the list pages next to the one in view. A page further away gives its picture
// up (src NULL) before the cache drops it, so no image object ever points at freed memory.
#define PIC_CACHE   6
#define PIC_MIN     16
#define PIC_MAX     200
typedef struct {
    int32_t tune;        // -1 = empty
    bool failed;         // reading it failed: don't try again (shows the icon)
    uint32_t used;       // last use (LRU)
    uint8_t *buf;
    lv_img_dsc_t dsc;
} pic_slot_t;
static pic_slot_t s_pics[PIC_CACHE];
static uint32_t s_pic_clock;
static int32_t s_pic_pin[4] = {-1, -1, -1, -1};   // tunes in use now: never dropped

static bool pic_pinned(int32_t tune)
{
    for (int i = 0; i < 4; i++) {
        if (s_pic_pin[i] == tune) {
            return true;
        }
    }
    return false;
}

// Read one picture file. False (and nothing allocated) if it is missing or not the format sync-tunes writes.
static bool pic_read(const char *name, pic_slot_t *slot)
{
    char path[48];
    snprintf(path, sizeof path, "%s/%s", BSP_TUNES_PATH, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGW(TAG, "picture %s: cannot open", path);
        return false;
    }
    uint8_t hdr[4];
    bool ok = fread(hdr, 1, 4, f) == 4;
    uint32_t h32 = (uint32_t)hdr[0] | (uint32_t)hdr[1] << 8 | (uint32_t)hdr[2] << 16 | (uint32_t)hdr[3] << 24;
    uint32_t cf = h32 & 0x1Fu, w = (h32 >> 10) & 0x7FFu, h = (h32 >> 21) & 0x7FFu;
    ok = ok && cf == LV_IMG_CF_TRUE_COLOR && w == h && w >= PIC_MIN && w <= PIC_MAX;
    uint32_t n = w * h * 2u;
    uint8_t *buf = ok ? heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    ok = buf && fread(buf, 1, n, f) == n && fgetc(f) == EOF;
    fclose(f);
    if (!ok) {
        free(buf);
        ESP_LOGW(TAG, "picture %s: not a %u..%u px round picture from sync-tunes", path, PIC_MIN, PIC_MAX);
        return false;
    }
    slot->buf = buf;
    memset(&slot->dsc, 0, sizeof(slot->dsc));
    slot->dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    slot->dsc.header.w = w;
    slot->dsc.header.h = h;
    slot->dsc.data_size = n;
    slot->dsc.data = buf;
    return true;
}

// The picture of tune `tune` (its brief's image name), or NULL: none, unreadable, or no room in the cache.
static const lv_img_dsc_t *pic_get(int32_t tune, const char *name)
{
    if (tune < 0 || !name || !name[0]) {
        return NULL;
    }
    pic_slot_t *victim = NULL;   // an empty slot, else the least recently used one not in use now
    bool victim_empty = false;
    for (int i = 0; i < PIC_CACHE; i++) {
        pic_slot_t *p = &s_pics[i];
        bool empty = !p->buf && !p->failed;
        if (!empty && p->tune == tune) {
            p->used = ++s_pic_clock;
            return p->failed ? NULL : &p->dsc;
        }
        if (empty) {
            if (!victim_empty) {
                victim = p;
                victim_empty = true;
            }
        } else if (!victim_empty && !pic_pinned(p->tune) && (!victim || p->used < victim->used)) {
            victim = p;
        }
    }
    if (!victim) {
        return NULL;
    }
    free(victim->buf);
    *victim = (pic_slot_t){.tune = tune, .used = ++s_pic_clock};
    uint32_t t0 = lv_tick_get();
    if (!pic_read(name, victim)) {
        victim->failed = true;
        return NULL;
    }
    ESP_LOGI(TAG, "picture %s for tune %d: %u px, read in %u ms", name, (int)tune + 1, (unsigned)victim->dsc.header.w,
             (unsigned)(lv_tick_get() - t0));
    return &victim->dsc;
}

// Show a picture (or the icon) in an icon / picture / ring trio, as on the home screen and the list pages.
static void pic_show(lv_obj_t *icon, lv_obj_t *img, lv_obj_t *ring, const lv_img_dsc_t *pic, uint32_t colour)
{
    if (!pic) {
        lv_img_set_src(img, NULL);
        lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ring, LV_OBJ_FLAG_HIDDEN);
        if (icon) {
            lv_obj_clear_flag(icon, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    lv_coord_t d = (lv_coord_t)pic->header.w, cy = PIC_Y;   // centred in the slot (tools/sync_tunes.py IMAGE_SIZE)
    lv_img_set_src(img, pic);
    lv_obj_align(img, LV_ALIGN_CENTER, 0, cy);
    lv_obj_set_size(ring, d + 2 * PIC_RING, d + 2 * PIC_RING);
    lv_obj_align(ring, LV_ALIGN_CENTER, 0, cy);
    lv_obj_set_style_border_color(ring, lv_color_hex(colour), 0);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(ring, LV_OBJ_FLAG_HIDDEN);
    if (icon) {
        lv_obj_add_flag(icon, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *pic_img(lv_obj_t *parent)
{
    lv_obj_t *img = lv_img_create(parent);
    lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
    return img;
}

static lv_obj_t *pic_ring(lv_obj_t *parent)
{
    lv_obj_t *r = plain(parent);
    lv_obj_set_style_radius(r, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(r, 2, 0);
    lv_obj_set_style_border_opa(r, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
    return r;
}

// ---- library picker -------------------------------------------------------------------------------------------
// With more than one library on the card (INDEX.BIN v5), swipe down opens this first: one page per library (its
// name, how many tunes, "Playing" on the one playing), in the tune list's style. Knob or flick to move, tap to open
// that library's tune list (on top of this; swipe right there comes back here), swipe right to go back home.
static lv_obj_t *s_pick, *s_pick_col, *s_pick_arc;
static bool s_pick_open;
static uint8_t s_pick_count, s_pick_sel;
static uint32_t s_pick_input_ms;

static void list_open(uint8_t li);
static lv_obj_t *title_label(lv_obj_t *parent);
static int title_lines(const char *shown, lv_coord_t *width);
static layout_t layout_stack(int lines, bool artist);

static void pick_close(const char *why)
{
    if (!s_pick_open) {
        return;
    }
    s_pick_open = false;
    slide_from(s_pick, false, FROM_TOP);
    ESP_LOGI(TAG, "library picker closed (%s)", why);
}

static void pick_mark(void)
{
    uint8_t n = s_pick_count ? s_pick_count : 1;
    int32_t span = 360 / n, start = s_pick_sel * 360 / n;
    lv_arc_set_angles(s_pick_arc, (uint16_t)start, (uint16_t)((start + span) % 360));
}

static void pick_page_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_pick_input_ms = lv_tick_get();
    } else if (code == LV_EVENT_CLICKED && s_pick_open) {   // no click after a drag that scrolled
        uint8_t li = (uint8_t)(uintptr_t)lv_obj_get_user_data(lv_event_get_target(e));
        s_pick_sel = li;
        ESP_LOGI(TAG, "library %u chosen", (unsigned)li + 1u);
        list_open(li);
    }
}

static void pick_col_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_SCROLL || code == LV_EVENT_PRESSED) {
        s_pick_input_ms = lv_tick_get();
    }
    if (code == LV_EVENT_SCROLL_END) {
        int32_t i = (lv_obj_get_scroll_x(s_pick_col) + PAGE_H / 2) / PAGE_H;
        s_pick_sel = (uint8_t)(i < 0 ? 0 : i >= s_pick_count ? s_pick_count - 1 : i);
        pick_mark();
    }
}

// Pages are made on first open: the libraries never change while the board runs.
static void pick_build(uint8_t count, uint8_t playing)
{
    s_pick_count = count;
    for (uint8_t li = 0; li < count; li++) {
        tune_library_t lib;
        if (!player_library(li, &lib)) {
            continue;
        }
        lv_obj_t *page = lv_obj_create(s_pick_col);
        lv_obj_remove_style_all(page);
        lv_obj_set_size(page, BSP_LCD_H_RES, PAGE_H);
        lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_user_data(page, (void *)(uintptr_t)li);
        lv_obj_add_event_cb(page, pick_page_event, LV_EVENT_ALL, NULL);
        lv_label_set_text(label(page, &lv_font_montserrat_48, COL_ACCENT, ICON_Y), LV_SYMBOL_DIRECTORY);
        char shown[TUNE_INDEX_MAX_LIBNAME + 1];
        text_for_font(shown, sizeof(shown), lib.name[0] ? lib.name : "Tunes");
        lv_obj_t *t = title_label(page);
        lv_label_set_text(t, shown);
        layout_t lay = layout_stack(title_lines(shown, NULL), true);
        lv_obj_align(t, LV_ALIGN_CENTER, 0, lay.title);
        lv_obj_t *sub = label(page, UI_FONT_SMALL, li == playing ? COL_TEXT : COL_DIM, lay.artist);
        lv_label_set_text_fmt(sub, "%u tune%s%s", (unsigned)lib.count, lib.count == 1 ? "" : "s",
                              li == playing ? SEP "playing" : "");
        lv_obj_set_user_data(sub, (void *)1);
    }
}

static void pick_open(void)
{
    player_status_t st;
    player_status_get(&st);
    if (!s_pick_count) {
        pick_build(st.library_count, st.library);
    }
    for (uint32_t c = 0; c < lv_obj_get_child_cnt(s_pick_col); c++) {   // "playing" on the library playing now
        lv_obj_t *pg = lv_obj_get_child(s_pick_col, (int32_t)c);
        uint8_t li = (uint8_t)(uintptr_t)lv_obj_get_user_data(pg);
        tune_library_t lib;
        for (uint32_t k = 0; player_library(li, &lib) && k < lv_obj_get_child_cnt(pg); k++) {
            lv_obj_t *ch = lv_obj_get_child(pg, (int32_t)k);
            if (lv_obj_get_user_data(ch) == (void *)1) {
                lv_label_set_text_fmt(ch, "%u tune%s%s", (unsigned)lib.count, lib.count == 1 ? "" : "s",
                                      li == st.library ? SEP "playing" : "");
                lv_obj_set_style_text_color(ch, li == st.library ? COL_TEXT : COL_DIM, 0);
            }
        }
    }
    s_pick_sel = st.library < s_pick_count ? st.library : 0;
    lv_obj_set_pos(s_pick, 0, 0);
    lv_obj_clear_flag(s_pick, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_pick);
    lv_obj_update_layout(s_pick);
    lv_obj_scroll_to_x(s_pick_col, s_pick_sel * PAGE_H, LV_ANIM_OFF);
    pick_mark();
    swipe_back_init_dir(&s_page_swipe, SWIPE_BACK_UP);   // it came down from the top: back is up
    slide_from(s_pick, true, FROM_TOP);
    s_pick_open = true;
    s_pick_input_ms = lv_tick_get();
    ESP_LOGI(TAG, "library picker open (%u libraries)", (unsigned)s_pick_count);
}

static void pick_knob(int32_t delta)
{
    int32_t i = s_pick_sel + delta;
    s_pick_sel = (uint8_t)(i < 0 ? 0 : i >= s_pick_count ? s_pick_count - 1 : i);
    lv_obj_scroll_to_x(s_pick_col, s_pick_sel * PAGE_H, LV_ANIM_ON);
    pick_mark();
}

static lv_obj_t *ring(lv_obj_t *parent);

static void pick_build_layer(void)
{
    s_pick = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_pick);
    lv_obj_set_size(s_pick, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(s_pick, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_pick, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_pick, LV_OBJ_FLAG_SCROLLABLE);
    s_pick_arc = ring(s_pick);
    s_pick_col = lv_obj_create(s_pick);
    lv_obj_remove_style_all(s_pick_col);
    lv_obj_set_size(s_pick_col, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_center(s_pick_col);
    lv_obj_set_flex_flow(s_pick_col, LV_FLEX_FLOW_ROW);   // side by side: swipe left/right between libraries
    lv_obj_set_scroll_dir(s_pick_col, LV_DIR_HOR);
    lv_obj_set_scroll_snap_x(s_pick_col, LV_SCROLL_SNAP_CENTER);
    lv_obj_add_flag(s_pick_col, LV_OBJ_FLAG_SCROLL_ONE);
    lv_obj_set_scrollbar_mode(s_pick_col, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_pick_col, pick_col_event, LV_EVENT_ALL, NULL);
    lv_obj_move_foreground(s_pick_arc);
    lv_obj_add_flag(s_pick, LV_OBJ_FLAG_HIDDEN);
}

// ---- tune list ----------------------------------------------------------------------------------------------
// One tune per page, laid out exactly like the tune screen (its icon, title and glow in the same places), so
// choosing one just fades the list away and the tune screen underneath looks the same. Scroll (one page per flick)
// or turn the knob to move; the ring shows where you are in the list (accent on tunes, menu colour on the menu pages). After the
// tunes, nothing else. The list is endless: after the last tune comes the first
// tune again, both ways (logic/list_wrap.h: a copy of the last page sits above the first, and of the first below
// the last).
// Pictures on the list pages: the page in view and its neighbours (wrapping) show theirs, every other page gives its
// picture up first, so the cache can reuse the memory.
static void list_pictures(int32_t page)
{
    int32_t near[3] = {page, (page + 1) % s_row_count, (page + s_row_count - 1) % s_row_count};
    for (int pass = 0; pass < 2; pass++) {   // pass 0: far pages let go; pass 1: near pages load
        if (pass == 1) {
            for (int k = 0; k < 3; k++) {
                s_pic_pin[1 + k] = near[k];
            }
        }
        for (uint32_t c = 0; c < lv_obj_get_child_cnt(s_col); c++) {
            lv_obj_t *pg = lv_obj_get_child(s_col, (int32_t)c);
            int32_t i = (int32_t)(uintptr_t)lv_obj_get_user_data(pg);
            if (i >= s_tune_rows || !s_briefs[i].image[0]) {
                continue;
            }
            bool is_near = i == near[0] || i == near[1] || i == near[2];
            if (is_near != (pass == 1)) {
                continue;
            }
            lv_obj_t *icon = NULL, *img = NULL, *ring = NULL;
            for (uint32_t k = 0; k < lv_obj_get_child_cnt(pg); k++) {
                lv_obj_t *ch = lv_obj_get_child(pg, (int32_t)k);
                void *tag = lv_obj_get_user_data(ch);
                icon = tag == (void *)4 ? ch : icon;
                img = tag == (void *)5 ? ch : img;
                ring = tag == (void *)6 ? ch : ring;
            }
            if (img && ring) {
                pic_show(icon, img, ring, is_near ? pic_get(s_list_first + i, s_briefs[i].image) : NULL,
                         s_briefs[i].colour);
            }
        }
    }
}

static void list_restyle(void)
{
    int32_t y = lv_obj_get_scroll_x(s_col), page = wrap_row_at(y, s_row_count, PAGE_H);
    if (page != s_spot_row) {
        list_pictures(page);
    }
    s_spot_row = page;
    // Position in the list: a short arc going round the ring as the list goes round (so it wraps too).
    int32_t span = 360 / s_row_count;
    int32_t start = wrap_pos_of(y, s_row_count, PAGE_H) * 360 / (s_row_count * PAGE_H);
    lv_arc_set_angles(s_list_arc, (uint16_t)start, (uint16_t)((start + span) % 360));   // end < start: arc crosses the top
    lv_obj_set_style_arc_color(s_list_arc, page >= s_tune_rows ? COL_SETTINGS : COL_ACCENT, LV_PART_INDICATOR);
}

static void fade_out(lv_obj_t *layer)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, layer);
    lv_anim_set_time(&a, 220);
    lv_anim_set_exec_cb(&a, anim_opa_cb);
    lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_ready_cb(&a, hide_when_done);
    lv_anim_start(&a);
}

// slide_back: slide out to the right (going back); otherwise fade in place (a tune was chosen: the page's icon and
// title are where the tune screen has them, so only the rest of the tune screen appears).
static void list_close(const char *why, bool slide_back)
{
    ESP_LOGI(TAG, "tune list closed (%s)", why);
    s_pic_pin[1] = s_pic_pin[2] = s_pic_pin[3] = -1;   // the pages keep their pictures until the list moves again
    s_list_open = false;
    if (slide_back) {
        slide_from(s_list, false, FROM_TOP);
    } else {
        fade_out(s_list);
    }
}

static void row_event(lv_event_t *e);
static void set_pill_event(lv_event_t *e);
static lv_obj_t *title_label(lv_obj_t *parent);
static int title_lines(const char *shown, lv_coord_t *width);
static layout_t layout_stack(int lines, bool artist);

// A tune page's line under the title when it isn't playing or a set: its artist, else how many speeds it has.
static void list_sub_default(lv_obj_t *sub, const player_tune_brief_t *b)
{
    if (b->artist[0]) {
        char shown[TUNE_INDEX_MAX_ARTIST + 1];
        text_for_font(shown, sizeof(shown), b->artist);
        lv_label_set_text(sub, shown);
    } else if (b->speed_count > 1) {
        lv_label_set_text_fmt(sub, "%u speeds", (unsigned)b->speed_count);
    } else {
        lv_label_set_text(sub, "");
    }
}

static lv_obj_t *list_page(uint16_t i)
{
    lv_obj_t *page = lv_obj_create(s_col);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, BSP_LCD_H_RES, PAGE_H);
    lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_user_data(page, (void *)(uintptr_t)i);
    lv_obj_add_event_cb(page, row_event, LV_EVENT_ALL, NULL);
    const player_tune_brief_t *b = &s_briefs[i];
#if UI_HAVE_ICONS
    lv_color_t c = lv_color_hex(b->colour);   // the tune's colour is on its icon only
    char glyph[5];
    text_utf8(b->icon, glyph);
    lv_obj_t *icon = label(page, UI_FONT_ICON, c, ICON_Y);
    lv_label_set_text(icon, b->icon ? glyph : "");
    lv_obj_set_user_data(icon, (void *)4);   // marks the icon (list_pictures swaps it for the picture)
#endif
    if (b->image[0]) {   // its picture replaces the icon while the page is near the one in view (list_pictures)
        lv_obj_set_user_data(pic_img(page), (void *)5);
        lv_obj_set_user_data(pic_ring(page), (void *)6);
    }
    char shown[TUNE_INDEX_MAX_TITLE + 1];
    text_for_font(shown, sizeof(shown), b->title);
    lv_obj_t *t = title_label(page);
    lv_label_set_text(t, shown);
    int lines = title_lines(shown, NULL);
    layout_t lay = layout_stack(lines, true);   // the sub line where the home screen has the artist
    lv_obj_align(t, LV_ALIGN_CENTER, 0, lay.title);
    lv_obj_t *sub = label(page, UI_FONT_SMALL, COL_DIM, lay.artist);
    lv_obj_set_user_data(sub, (void *)1);   // marks the line list_open rewrites ("Now playing")
    lv_obj_set_width(sub, 280);             // "then <partner>" can be long: cut with "..." inside the circle
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
    list_sub_default(sub, b);
    if (b->partner >= 0) {   // it has a partner in a set of two: Single | Set at the bottom
        lv_obj_t *pill = plain(page);
        lv_obj_set_size(pill, SET_PILL_W, SET_PILL_H);
        lv_obj_align(pill, LV_ALIGN_CENTER, 0,
                     (lv_coord_t)(lay.artist + lv_font_get_line_height(UI_FONT_SMALL) / 2 + SET_PILL_GAP +
                                  SET_PILL_H / 2));
        lv_obj_set_style_radius(pill, SET_PILL_H / 2, 0);
        lv_obj_set_style_bg_color(pill, COL_RING_BG, 0);
        lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
        lv_obj_set_user_data(pill, (void *)3);   // marks the pill (list_mark_pages restyles it)
        for (int h = 0; h < 2; h++) {
            lv_obj_t *half = spk_box(pill, SET_PILL_W / 2 - 4, SET_PILL_H - 8, true, set_pill_event,
                                     (void *)(uintptr_t)h);
            lv_obj_set_style_bg_color(half, COL_ACCENT, 0);   // the accent, like the tune pages' ring
            lv_obj_align(half, h ? LV_ALIGN_RIGHT_MID : LV_ALIGN_LEFT_MID, h ? -4 : 4, 0);
            spk_box_label(half, h ? "Set" : "Single", COL_TEXT);   // as on the Audio output page
            spk_seg_style(half, h == 0);
        }
    }
    return page;
}

// Pages for library li (its tunes only). Pages of another library are deleted first.
static bool list_build(uint8_t li)
{
    tune_library_t lib;
    if (!player_library(li, &lib) || lib.count == 0) {
        return false;
    }
    if (s_rows) {
        s_pic_pin[1] = s_pic_pin[2] = s_pic_pin[3] = -1;
        lv_obj_clean(s_col);   // the pages (and their pictures' image objects) go; cached pictures stay
        free(s_rows);
        free(s_briefs);
        free(s_list_set);
        s_rows = NULL;
        s_list_lib = -1;
    }
    uint16_t tunes = lib.count;
    s_list_first = lib.first;
    s_rows = calloc((size_t)tunes + MENU_ROWS, sizeof(*s_rows));
    s_briefs = heap_caps_calloc(tunes, sizeof(*s_briefs), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_list_set = calloc(tunes, sizeof(*s_list_set));
    if (!s_rows || !s_briefs || !s_list_set) {
        free(s_rows);
        free(s_briefs);
        free(s_list_set);
        s_rows = NULL;
        s_briefs = NULL;
        s_list_set = NULL;
        return false;
    }
    s_tune_rows = tunes;
    s_row_count = (uint16_t)(tunes + MENU_ROWS);   
    for (uint16_t i = 0; i < tunes; i++) {   // cache: tune_index_get walks the index from the start each time
        player_tune_brief_t *b = &s_briefs[i];
        if (!player_tune_brief((uint16_t)(lib.first + i), b)) {
            strlcpy(b->title, "?", sizeof(b->title));
            b->colour = 0x8C8C8C;
            b->partner = -1;
        }
        // partner: a tune index -> a row (always in the same library, player_tune_brief)
        b->partner = b->partner >= lib.first && b->partner - lib.first < tunes ? (int16_t)(b->partner - lib.first) : -1;
    }
    s_list_lib = li;
    list_page((uint16_t)(s_row_count - 1u));   // copy of the last page, above the first (logic/list_wrap.h)
    for (uint16_t i = 0; i < s_row_count; i++) {
        s_rows[i] = list_page(i);
    }
    list_page(0);                              // copy of the first page, below the last
    return true;
}

// Each tune page's sub line: "Now playing" on the tune playing, "then <partner>" when Set is chosen, else its number
// of speeds; and its Single | Set pill. Copies of pages included (logic/list_wrap.h).
static void list_mark_pages(void)
{
    for (uint32_t c = 0; c < lv_obj_get_child_cnt(s_col); c++) {
        lv_obj_t *pg = lv_obj_get_child(s_col, (int32_t)c);
        uint16_t i = (uint16_t)(uintptr_t)lv_obj_get_user_data(pg);
        if (i >= s_tune_rows) {
            continue;
        }
        bool set = s_list_set[i] && s_briefs[i].partner >= 0;
        for (uint32_t k = 0; k < lv_obj_get_child_cnt(pg); k++) {
            lv_obj_t *ch = lv_obj_get_child(pg, (int32_t)k);
            if (lv_obj_get_user_data(ch) == (void *)3) {   // the pill
                spk_seg_style(lv_obj_get_child(ch, 0), !set);
                spk_seg_style(lv_obj_get_child(ch, 1), set);
                continue;
            }
            if (lv_obj_get_user_data(ch) != (void *)1) {
                continue;
            }
            if ((int32_t)i == s_list_playing) {
                lv_label_set_text(ch, "Now playing");
                lv_obj_set_style_text_color(ch, COL_TEXT, 0);
                continue;
            }
            if (set) {
                char shown[TUNE_INDEX_MAX_TITLE + 1];
                text_for_font(shown, sizeof(shown), s_briefs[s_briefs[i].partner].title);
                lv_label_set_text_fmt(ch, "then %s", shown);
            } else {
                list_sub_default(ch, &s_briefs[i]);
            }
            lv_obj_set_style_text_color(ch, COL_DIM, 0);
        }
    }
}

static void list_open(uint8_t li)
{
    player_status_t st;
    player_status_get(&st);
    if (st.tune_count == 0 || ((!s_rows || s_list_lib != li) && !list_build(li))) {
        return;
    }
    int32_t row = (int32_t)st.tune - s_list_first;
    bool here = row >= 0 && row < s_tune_rows;   // the tune playing is in this library
    s_list_sel = here ? row : 0;
    lv_anim_del(&s_list_pos, NULL);
    s_list_knob_target = false;
    s_spot_row = -1;
    s_list_playing = here ? row : -1;
    memset(s_list_set, 0, s_tune_rows * sizeof(*s_list_set));   // every page starts on Single...
    if (here) {
        s_list_set[row] = st.set;                                 // ...except the tune playing: how it plays now
    }
    list_mark_pages();
    lv_obj_set_pos(s_list, 0, 0);
    lv_obj_clear_flag(s_list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_list);   // over the library picker
    lv_obj_update_layout(s_list);
    lv_obj_scroll_to_x(s_col, wrap_column_y(s_list_sel * PAGE_H, s_row_count, PAGE_H), LV_ANIM_OFF);
    list_restyle();
    swipe_back_init_dir(&s_page_swipe, SWIPE_BACK_UP);   // it came down from the top: back is up
    slide_from(s_list, true, FROM_TOP);
    s_list_open = true;
    s_list_input_ms = lv_tick_get();
    ESP_LOGI(TAG, "tune list open (library %u: %u tunes)", (unsigned)li + 1u, (unsigned)s_tune_rows);
}

static void list_touched(void)
{
    s_list_input_ms = lv_tick_get();
    if (s_list_knob_target) {   // touched while the knob was moving it: finish on the nearest page, as LVGL would
        lv_anim_del(&s_list_pos, NULL);
        int32_t y = lv_obj_get_scroll_x(s_col);
        lv_obj_scroll_to_x(s_col, (y + PAGE_H / 2) / PAGE_H * PAGE_H, LV_ANIM_ON);
    }
    s_list_knob_target = false;
    s_press_while_moving = lv_tick_get() - s_list_scroll_ms < LIST_MOVING_MS;
}

static void row_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        list_touched();
    } else if (code == LV_EVENT_CLICKED && s_list_open) {   // LVGL sends no click after a drag that scrolled
        if (s_press_while_moving) {
            ESP_LOGI(TAG, "tap stopped the list");
            return;
        }
        uint16_t i = (uint16_t)(uintptr_t)lv_obj_get_user_data(lv_event_get_target(e));
        player_status_t st;
        player_status_get(&st);
        bool set = s_list_set[i] && s_briefs[i].partner >= 0;
        uint16_t tune = (uint16_t)(s_list_first + i);
        bool same = tune == st.tune && set == st.set;
        if (!same) {
            player_task_select_tune(tune, set);
        }
        pick_close("tune chosen");
        list_close(same ? "current tune tapped" : set ? "set chosen" : "tune chosen", false);
    }
}

// Single | Set on a paired tune's page: only switches what tapping the page will play.
static void set_pill_event(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || !s_list_open) {
        return;
    }
    lv_obj_t *page = lv_obj_get_parent(lv_obj_get_parent(lv_event_get_target(e)));   // half -> pill -> page
    uint16_t i = (uint16_t)(uintptr_t)lv_obj_get_user_data(page);
    bool set = lv_event_get_user_data(e) != NULL;
    s_list_input_ms = lv_tick_get();
    if (i < s_tune_rows && s_list_set[i] != set) {
        s_list_set[i] = set;
        list_mark_pages();
        ESP_LOGI(TAG, "list: \"%s\" -> %s", s_briefs[i].title, set ? "Set" : "Single");
    }
}

static void col_event(lv_event_t *e)
{
    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED:
        list_touched();
        break;
    case LV_EVENT_SCROLL:
        list_restyle();
        s_list_input_ms = s_list_scroll_ms = lv_tick_get();
        break;
    case LV_EVENT_SCROLL_END:
        if (!s_list_knob_target) {
            s_list_sel = wrap_row_at(lv_obj_get_scroll_x(s_col), s_row_count, PAGE_H);
        }
        list_restyle();
        break;
    default:
        break;
    }
}

// ---- timeline ring ------------------------------------------------------------------------------------------
// The whole tune once round the edge, starting at the top: one segment per speed, its length in proportion to the
// speed's duration, in the speed's colour; the played part bright, the rest dim (logic/look.h timeline_*).
// Tapping a segment plays that speed from its start.
static uint16_t deg(int32_t d10) { return (uint16_t)(((d10 + 5) / 10) % 360); }

static void timeline_build(const player_status_t *st)
{
    uint8_t n = st->speed_count > TUNE_INDEX_MAX_MARKERS ? TUNE_INDEX_MAX_MARKERS : st->speed_count;
    s_tl_count = st->total_ms ? n : 0;
    memcpy(s_tl_bounds, st->speed_bounds_ms, sizeof(s_tl_bounds));
    if (s_tl_count) {
        timeline_layout(s_tl_bounds, s_tl_count, TL_GAP_D10, s_tl_a0, s_tl_a1);
    }
    for (uint8_t i = 0; i < TUNE_INDEX_MAX_MARKERS; i++) {
        lv_obj_t *a = s_tl_seg[i];
        s_tl_shown_end[i] = -1;
        if (i >= s_tl_count) {
            lv_obj_add_flag(a, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_color_t c = speed_colour(i, s_tl_count);
        lv_arc_set_bg_angles(a, deg(s_tl_a0[i]), deg(s_tl_a1[i]));
        lv_obj_set_style_arc_color(a, c, LV_PART_MAIN);
        lv_obj_set_style_arc_color(a, c, LV_PART_INDICATOR);
        lv_obj_clear_flag(a, LV_OBJ_FLAG_HIDDEN);
    }
    // Set: a small dark nick on the ring where the partner takes over inside each speed.
    for (uint8_t i = 0; i < TUNE_INDEX_MAX_MARKERS; i++) {
        lv_obj_t *n = s_tl_notch[i];
        if (!st->set || i >= s_tl_count) {
            lv_obj_add_flag(n, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        // Same mapping as the played part: the handover time's angle inside segment i (tenths of a degree from
        // the top, clockwise), then onto the ring's middle line (radius 173: the arcs are 352 px across, 6 px wide).
        double a = timeline_played_d10(s_tl_bounds, i, st->handover_ms[i], s_tl_a0, s_tl_a1) * M_PI / 1800.0;
        lv_coord_t x = (lv_coord_t)lround(BSP_LCD_H_RES / 2.0 + 173.0 * sin(a));
        lv_coord_t y = (lv_coord_t)lround(BSP_LCD_V_RES / 2.0 - 173.0 * cos(a));
        lv_obj_set_pos(n, x - 2, y - 2);
        lv_obj_clear_flag(n, LV_OBJ_FLAG_HIDDEN);
    }
}

static void timeline_show(uint8_t speed, uint32_t position_ms)
{
    for (uint8_t i = 0; i < s_tl_count; i++) {
        int32_t end = i < speed ? s_tl_a1[i]
                    : i > speed ? s_tl_a0[i]
                                : timeline_played_d10(s_tl_bounds, i, position_ms, s_tl_a0, s_tl_a1);
        int16_t e = (int16_t)deg(end);
        if (e == s_tl_shown_end[i]) {
            continue;
        }
        s_tl_shown_end[i] = e;
        bool any = e != deg(s_tl_a0[i]);
        lv_obj_set_style_arc_opa(s_tl_seg[i], any ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_INDICATOR);
        if (any) {
            lv_arc_set_angles(s_tl_seg[i], deg(s_tl_a0[i]), (uint16_t)e);
        }
    }
}

// Title box: centred, wraps, at most 2 lines. Its y comes from layout_stack.
static lv_obj_t *title_label(lv_obj_t *parent)
{
    lv_obj_t *t = label(parent, UI_FONT_TEXT, COL_TEXT, TITLE_TOP);
    lv_obj_set_width(t, TITLE_W);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_height(t, 2 * lv_font_get_line_height(UI_FONT_TEXT), 0);
    return t;
}

// Lines the title takes when wrapped at TITLE_W (at most 2 are shown).
static int title_lines(const char *shown, lv_coord_t *width)
{
    lv_point_t sz;
    lv_coord_t lh = lv_font_get_line_height(UI_FONT_TEXT);
    lv_txt_get_size(&sz, shown, UI_FONT_TEXT, 0, 0, TITLE_W, LV_TEXT_FLAG_NONE);
    if (width) {
        *width = sz.x;
    }
    int n = (sz.y + lh - 1) / lh;
    return n < 1 ? 1 : n;
}

// The column under the picture, top down: title (1 or 2 lines), artist (if any), time, speed name. Centre y of
// each. A long title with an artist needs more room: the gap above the time shrinks first, then the column moves up.
static layout_t layout_stack(int lines, bool artist)
{
    int32_t lt = lv_font_get_line_height(UI_FONT_TEXT), ls = lv_font_get_line_height(UI_FONT_SMALL);
    int32_t lm = lv_font_get_line_height(UI_FONT_TIME);
    lines = lines > 2 ? 2 : lines < 1 ? 1 : lines;
    int32_t below_title = TITLE_TOP + lines * lt + (artist ? GAP_ARTIST + ls : 0);
    int32_t gap = GAP_TIME, over = below_title + gap + lm + GAP_SUB + ls - STACK_BOTTOM;
    if (over > 0) {
        int32_t g = over < GAP_TIME - 4 ? over : GAP_TIME - 4;
        gap -= g;
        over -= g;
    }
    over = over > 0 ? over : 0;
    layout_t l;
    l.title = (lv_coord_t)(TITLE_TOP + lines * lt / 2 - over);
    l.artist = (lv_coord_t)(TITLE_TOP + lines * lt + GAP_ARTIST + ls / 2 - over);
    l.time = (lv_coord_t)(below_title + gap + lm / 2 - over);
    l.sub = (lv_coord_t)(below_title + gap + lm + GAP_SUB + ls / 2 - over);
    return l;
}

// Evidence that every title fits: wrapped at TITLE_W, how many lines, how far the box's corners reach from the
// centre (the disc inside the ring has radius RING_INNER_R), and where the column goes for 2-line titles.
static void title_check_fit(uint16_t tunes)
{
    lv_coord_t lh = lv_font_get_line_height(UI_FONT_TEXT);
    float worst = 0;
    int too_long = 0;
    char worst_title[TUNE_INDEX_MAX_TITLE + 1] = "";
    for (uint16_t i = 0; i < tunes; i++) {
        player_tune_brief_t b;
        char shown[TUNE_INDEX_MAX_TITLE + 1];
        if (!player_tune_brief(i, &b)) {
            continue;
        }
        text_for_font(shown, sizeof(shown), b.title);
        lv_coord_t w;
        int lines = title_lines(shown, &w);
        layout_t l = layout_stack(lines, b.artist[0] != 0);
        int shown_lines = lines > 2 ? 2 : lines;
        float dx = w / 2.0f, dy = l.title + shown_lines * lh / 2.0f;   // the bottom corners are the far ones now
        float r = sqrtf(dx * dx + dy * dy);
        too_long += lines > 2;
        if (r > worst) {
            worst = r;
            strlcpy(worst_title, b.title, sizeof(worst_title));
        }
        if (lines > 1) {
            ESP_LOGI(TAG, "title \"%s\": %d lines, %d px wide%s; title y %d, time y %d, speed y %d", b.title, lines,
                     (int)w, b.artist[0] ? ", artist" : "", l.title, l.time, l.sub);
        }
    }
    ESP_LOGI(TAG, "titles: %u checked, %d over 2 lines; farthest corner %.0f px (\"%s\"), limit %d, disc %d",
             (unsigned)tunes, too_long, (double)worst, worst_title, TITLE_SAFE_R, RING_INNER_R);
}

// ---- main screen input --------------------------------------------------------------------------------------
// Every touch on the home screen goes through logic/touch_gesture.h (decided on release; see docs/plan-backlog.md
// §2), not LVGL's click/gesture events. Each one is logged, so the thresholds can be checked against real touches.
static void home_tap(int16_t x, int16_t y)
{
    int32_t dx = x - BSP_LCD_H_RES / 2, dy = y - BSP_LCD_V_RES / 2;
    if (abs(dx) <= AUTO_BTN_W / 2 && abs(dy - AUTO_TOUCH_Y) <= AUTO_BTN_H / 2) {   // auto-play: next mode
        s_autoplay = autoplay_cycle(s_autoplay);
        settings_save_u8(SETTING_AUTOPLAY, s_autoplay);
        player_task_set_autoplay(s_autoplay);
        s_auto_changed_ms = lv_tick_get();
        ESP_LOGI(TAG, "auto-play: %s", autoplay_name(s_autoplay));
        return;
    }
    if (s_tl_count && ring_hit(dx, dy, TL_TOUCH_IN, TL_TOUCH_OUT)) {   // the band round the edge: a speed
        int32_t a = angle_d10(dx, dy);
        uint8_t to = timeline_segment_at(a, s_tl_count, s_tl_a0, s_tl_a1);
        ESP_LOGI(TAG, "ring tapped at %d deg: speed %u of %u", (int)(((a % 3600) + 3600) % 3600 / 10),
                 (unsigned)to + 1u, (unsigned)s_tl_count);
        player_task_play_speed(to);
        return;
    }
    if (tap_detector_tap(&s_taps, lv_tick_get()) == TAP_DOUBLE) {   // single taps: controls_poll, after the wait
        ESP_LOGI(TAG, "double-tap: restart speed");
        player_task_restart_speed();
    }
}


static void home_touch_poll(uint32_t now)
{
    lv_indev_t *indev = lv_indev_get_next(NULL);   // the touch panel (the knob is not an LVGL input)
    if (!indev) {
        return;
    }
    bool pressed = indev->proc.state == LV_INDEV_STATE_PRESSED;
    lv_point_t p = indev->proc.types.pointer.act_point;
    if (s_tg_skip) {   // a touch that started on a page that has closed since: wait for its release
        s_tg_skip = pressed;
        return;
    }
    tg_event_t e = touch_gesture_update(&s_tg, pressed, p.x, p.y, now);
    if (e == TG_NONE || e == TG_PRESS) {
        return;
    }
    if (e == TG_DRAG) {
        lv_indev_wait_release(indev);   // a drag is never a click on anything underneath
        return;
    }
    ESP_LOGI(TAG, "touch: %s at (%d, %d), dx %d, dy %d, %u ms, v %d/%d px/s", tg_event_name(e), s_tg.x0, s_tg.y0,
             s_tg.x - s_tg.x0, s_tg.y - s_tg.y0, (unsigned)(s_tg.t_last - s_tg.t0), (int)s_tg.vx, (int)s_tg.vy);
    switch (e) {
    case TG_TAP:
        home_tap(s_tg.x0, s_tg.y0);
        break;
    case TG_LONG:   // the hold window (3 s): the knob does what turning doesn't (logic/prefs.h knob_mode_t)
        volume_mode_enter(&s_vol_mode, now);
        ESP_LOGI(TAG, "hold: turn the knob to %s for 3 s", s_knob_mode == KNOB_TURN_VOLUME ? "seek" : "set the volume");
        break;
    case TG_SWIPE_DOWN: {   // the tune list, or the library picker first when the card holds several
        player_status_t st;
        player_status_get(&st);
        if (st.library_count > 1) {
            pick_open();
        } else {
            list_open(st.library);
        }
        break;
    }
    case TG_SWIPE_UP:
        set_open();
        break;
    case TG_SWIPE_LEFT:    // next tune (like a music player: the next one comes in from the right)
    case TG_SWIPE_RIGHT: { // previous tune; both within the library, wrapping, at the start speed, as single tunes
        player_status_t st;
        player_status_get(&st);
        if (st.lib_count > 1 && st.tune >= st.lib_first && st.tune - st.lib_first < st.lib_count) {
            uint16_t in = (uint16_t)(st.tune - st.lib_first);
            uint16_t to = e == TG_SWIPE_LEFT ? (uint16_t)((in + 1u) % st.lib_count)
                                             : (uint16_t)((in + st.lib_count - 1u) % st.lib_count);
            ESP_LOGI(TAG, "%s: tune %u -> %u", e == TG_SWIPE_LEFT ? "next" : "previous", (unsigned)st.tune + 1u,
                     (unsigned)(st.lib_first + to) + 1u);
            player_task_select_tune((uint16_t)(st.lib_first + to), false);
        }
        break;
    }
    default:   // cancel: nothing
        break;
    }
}

// ---- pages: swipe right to go back (the page follows the finger, logic/swipe_back.h) ---------------------------
static void page_swipe_done(lv_anim_t *a)
{
    lv_obj_t *layer = (lv_obj_t *)a->var;
    if (abs(lv_obj_get_x_aligned(layer)) >= BSP_LCD_H_RES || abs(lv_obj_get_y_aligned(layer)) >= BSP_LCD_V_RES) {
        lv_obj_add_flag(layer, LV_OBJ_FLAG_HIDDEN);   // it went: reset it for next time
        lv_obj_set_pos(layer, 0, 0);
    }
}

// Back the way the page came (s_page_swipe.dir): it follows the finger. True once it has gone back (it then slides
// out by itself). Settings: only from a touch that starts with its rows at the top (else the touch scrolls them).
static bool page_swipe_poll(lv_obj_t *layer, uint32_t now)
{
    lv_indev_t *indev = lv_indev_get_next(NULL);
    if (!indev) {
        return false;
    }
    bool pressed = indev->proc.state == LV_INDEV_STATE_PRESSED;
    lv_point_t p = indev->proc.types.pointer.act_point;
    bool was_down = s_page_swipe.down;
    swipe_back_event_t ev = swipe_back_update(&s_page_swipe, pressed, p.x, p.y, now);
    if (!was_down && s_page_swipe.down && layer == s_set && lv_obj_get_scroll_y(s_set_list) > 0) {
        s_page_swipe.blocked = true;
    }
    if (ev == SWIPE_BACK_IDLE) {
        return false;
    }
    swipe_back_dir_t dir = s_page_swipe.dir;
    lv_coord_t off = (lv_coord_t)s_page_swipe.offset;
    if (ev == SWIPE_BACK_STARTED) {
        lv_indev_wait_release(indev);   // this touch is a swipe now: no tap, no scroll
        lv_anim_del(layer, NULL);
        lv_obj_set_style_opa(layer, LV_OPA_COVER, 0);
        lv_obj_set_pos(layer, 0, 0);
    }
    if (ev == SWIPE_BACK_STARTED || ev == SWIPE_BACK_DRAGGING) {
        if (dir == SWIPE_BACK_RIGHT) {
            lv_obj_set_x(layer, off);
        } else {
            lv_obj_set_y(layer, dir == SWIPE_BACK_UP ? (lv_coord_t)-off : off);
        }
        return false;
    }
    bool go = ev == SWIPE_BACK_GO;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, layer);
    lv_anim_set_time(&a, 180);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    if (dir == SWIPE_BACK_RIGHT) {
        lv_anim_set_exec_cb(&a, anim_x_cb);
        lv_anim_set_values(&a, lv_obj_get_x_aligned(layer), go ? BSP_LCD_H_RES : 0);
    } else {
        lv_anim_set_exec_cb(&a, anim_y_cb);
        lv_anim_set_values(&a, lv_obj_get_y_aligned(layer),
                           go ? (dir == SWIPE_BACK_UP ? -BSP_LCD_V_RES : BSP_LCD_V_RES) : 0);
    }
    lv_anim_set_ready_cb(&a, page_swipe_done);
    lv_anim_start(&a);
    return go;
}

// ---- tune list: knob and wrap -----------------------------------------------------------------------------------
// The knob animates an unwrapped position, so it can go round and round; each frame shows it in the column.
static void list_pos_anim_cb(void *var, int32_t v)
{
    (void)var;
    s_list_pos = v;
    lv_obj_scroll_to_x(s_col, wrap_column_y(v, s_row_count, PAGE_H), LV_ANIM_OFF);
}

static void list_pos_anim_done(lv_anim_t *a)
{
    (void)a;
    s_list_knob_target = false;
}

static void list_knob(int32_t delta)
{
    if (!s_list_knob_target) {   // start from where the list is now (a flick may have moved it)
        s_list_pos = wrap_pos_of(lv_obj_get_scroll_x(s_col), s_row_count, PAGE_H);
        s_list_target = (s_list_pos + PAGE_H / 2) / PAGE_H;   // not wrapped: may be s_row_count (= page 0, one on)
    }
    s_list_target += delta;
    s_list_sel = wrap_index(s_list_target, s_row_count);
    s_list_knob_target = true;
    lv_anim_del(&s_list_pos, NULL);   // a new click restarts the animation from where it has got to
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &s_list_pos);
    lv_anim_set_exec_cb(&a, list_pos_anim_cb);
    lv_anim_set_values(&a, s_list_pos, s_list_target * PAGE_H);
    lv_anim_set_time(&a, LIST_KNOB_ANIM_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_ready_cb(&a, list_pos_anim_done);
    lv_anim_start(&a);
}

// A flick that came to rest on one of the two copies: move to its twin, which looks the same (no visible change).
// Done here, not in the scroll event, so it never runs inside LVGL's own scroll handling.
static void list_settle_on_twin(void)
{
    lv_indev_t *indev = lv_indev_get_next(NULL);   // the touch panel
    if (s_list_knob_target || (indev && indev->proc.state == LV_INDEV_STATE_PRESSED) || lv_anim_get(s_col, NULL)) {
        return;   // still moving or held
    }
    int32_t y = lv_obj_get_scroll_x(s_col), twin = wrap_twin_y(y, s_row_count, PAGE_H);
    if (twin != y && y % PAGE_H == 0) {
        lv_obj_scroll_to_x(s_col, twin, LV_ANIM_OFF);
    }
}

// How long since `since`, 0 if `since` is later than `now` (a page opened during this poll stamps lv_tick_get(), which
// can be past the poll's `now`: unsigned, that difference wrapped round and closed the page at once, 2026-12-05).
static uint32_t idle_for(uint32_t now, uint32_t since)
{
    return (int32_t)(now - since) > 0 ? now - since : 0;
}

static void screen_apply(screen_state_t want, const char *why)
{
    if (want == s_screen) {
        return;
    }
    if (s_screen == SCREEN_OFF) {
        s_refresh_all = true;   // nothing was drawn while dark
    }
    s_screen = want;
    bsp_backlight_set(screen_duty(want, bright_duty(s_bright)));
    ESP_LOGI(TAG, "screen %s (%s)", screen_state_name(want), why);
}

// Any input keeps the screen on; while it is dark the first input only wakes it. Returns the knob clicks left to act on.
static int32_t screen_input(uint32_t now, int32_t delta)
{
    lv_indev_t *indev = lv_indev_get_next(NULL);
    bool touching = indev && indev->proc.state == LV_INDEV_STATE_PRESSED;
    if (touching || delta) {
        if (s_screen == SCREEN_OFF && s_revealed) {
            screen_apply(SCREEN_ON, touching ? "touch" : "knob");
            if (touching) {
                lv_indev_wait_release(indev);   // this touch did its job: no tap on anything
                touch_gesture_init(&s_tg);
                s_tg_skip = true;
            }
            delta = 0;
        }
        s_input_ms = now;
    }
    if (s_revealed) {
        screen_apply(screen_state(now - s_input_ms, s_shown.state == PLAYER_PLAYING, s_on_usb), "idle");
    }
    return delta;
}

static void controls_poll(lv_timer_t *t)
{
    (void)t;
    uint32_t now = lv_tick_get();
    int32_t delta = screen_input(now, bsp_knob_take_delta());

    if (tap_detector_poll(&s_taps, now) == TAP_SINGLE) {
        player_task_tap();
    }
    if (s_spk_open || s_list_open || s_set_open || s_pick_open) {   // a page is open: home sees no touches until one that starts there
        touch_gesture_init(&s_tg);
        s_tg_skip = true;
    } else {
        home_touch_poll(now);
    }
    if (s_spk_open) {
        spk_swipe_poll(now);
        if (delta) {
            spk_knob(delta);
        }
        s_set_input_ms = now;   // settings under it stays open
    } else if (s_set_open) {
        if (page_swipe_poll(s_set, now)) {
            s_set_open = false;
            ESP_LOGI(TAG, "settings closed (swipe down)");
        }
        if (delta) {
            set_knob(delta);
            s_set_input_ms = now;
        }
        lv_indev_t *indev = lv_indev_get_next(NULL);
        if (indev && indev->proc.state == LV_INDEV_STATE_PRESSED) {
            s_set_input_ms = now;
        }
        if (idle_for(now, s_set_input_ms) >= LIST_IDLE_MS) {
            set_close("idle");
        }
    } else if (s_list_open) {
        if (page_swipe_poll(s_list, now)) {
            s_list_open = false;
            s_pick_input_ms = now;   // back to the picker, if it is underneath
            ESP_LOGI(TAG, "tune list closed (swipe up)%s", s_pick_open ? ": back to the libraries" : "");
        }
        if (delta) {
            list_knob(delta);
            s_list_input_ms = now;
        }
        list_settle_on_twin();
        if (idle_for(now, s_list_input_ms) >= LIST_IDLE_MS) {
            list_close("idle", true);
            pick_close("idle");
        }
    } else if (s_pick_open) {
        if (page_swipe_poll(s_pick, now)) {
            s_pick_open = false;
            ESP_LOGI(TAG, "library picker closed (swipe up)");
        }
        if (delta) {
            pick_knob(delta);
            s_pick_input_ms = now;
        }
        if (idle_for(now, s_pick_input_ms) >= LIST_IDLE_MS) {
            pick_close("idle");
        }
    } else if (volume_mode_active(&s_vol_mode, now) != (s_knob_mode == KNOB_TURN_VOLUME)) {
        // volume: turning in knob mode "volume", or during the hold window in knob mode "seek"
        if (delta && s_knob_mode == KNOB_TURN_SEEKS) {
            volume_mode_touch(&s_vol_mode, now);
        }
        if (delta) {
            int32_t v = volume_apply(s_volume, delta);
            volume_mode_touch(&s_vol_mode, now);
            if (v != s_volume) {
                s_volume = v;
                bsp_audio_set_gain_q15(volume_gain_q15(v));
                s_volume_dirty = true;
                s_volume_changed_ms = now;
                ESP_LOGI(TAG, "volume %d (gain %u/32767)", (int)v, (unsigned)volume_gain_q15(v));
            }
        }
    } else {
        if (delta && s_knob_mode == KNOB_TURN_VOLUME) {
            volume_mode_touch(&s_vol_mode, now);   // seeking in the hold window keeps it open
        }
        knob_seek_add(&s_seek, delta, now);
    }
    int32_t clicks;
    if (knob_seek_take(&s_seek, now, &clicks)) {
        player_task_seek(clicks);
    }
    if (s_volume_dirty && now - s_volume_changed_ms >= VOLUME_SAVE_MS) {
        s_volume_dirty = false;
        settings_save_volume(s_volume);
    }
}

// ---- drawing ------------------------------------------------------------------------------------------------
// Battery icon: outline and a fill for the level, only while on battery.
static void battery_show(void)
{
    static battery_state_t shown;
    static bool any;
    static uint32_t logged_ms;
    uint32_t mv = bsp_supply_mv();
    battery_state_t b = battery_update(&s_battery, mv);
    uint32_t now = lv_tick_get();
    if (!b.known) {
        return;
    }
    bool changed = !any || b.plugged != shown.plugged || b.level != shown.level;
    if (changed || now - logged_ms >= BATTERY_LOG_MS) {
        if (b.plugged) {
            ESP_LOGI(TAG, "battery: on USB (%u mV)", (unsigned)mv);
        } else {
            ESP_LOGI(TAG, "battery: %u mV, level %u%%", (unsigned)mv, (unsigned)b.level);
        }
        logged_ms = now;
    }
    if (!changed) {
        return;
    }
    any = true;
    shown = b;
    s_on_usb = b.plugged;
    if (b.plugged) {   // on USB the pin reads the USB supply, not the cell: show nothing
        lv_obj_add_flag(s_batt, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(s_batt, LV_OBJ_FLAG_HIDDEN);
    lv_coord_t w = (lv_coord_t)(b.level * 18u / 100u);
    lv_obj_set_width(s_batt_fill, w < 2 ? 2 : w);
    lv_obj_set_style_bg_color(s_batt_fill, b.level <= 10 ? COL_EMPTY : b.level <= 20 ? COL_LOW : COL_DIM, 0);
}

static void battery_tick(uint32_t now)   // every BATTERY_SAMPLE_MS (logic/battery.h smooths at that rate)
{
    static uint32_t battery_ms;
    static bool battery_once;
    if (!battery_once || now - battery_ms >= BATTERY_SAMPLE_MS) {
        battery_once = true;
        battery_ms = now;
        battery_show();
    }
}

// Remember where we are (NVS), sparingly: logic/controls.h resume_should_save.
static void resume_save(uint32_t now, const player_status_t *st)
{
    if (st->tune_count && st->state != PLAYER_ERROR && st->state != PLAYER_IDLE &&
        resume_should_save(&s_saver, now, st->tune_id ^ st->library_id, st->elapsed_ms, st->set,
                           st->state == PLAYER_PLAYING)) {
        // (the saver only compares IDs: tune ^ library also notices the same title in another library)
        settings_save_resume(st->tune_id, st->elapsed_ms, st->set, st->library_id);
    }
}

static void ui_refresh(lv_timer_t *t)
{
    (void)t;
    static int32_t shown_volume = -2;
    uint32_t now = lv_tick_get();
    player_status_t st;
    player_status_get(&st);
    if (s_screen == SCREEN_OFF) {   // dark: draw nothing (saves the CPU and the display bus); keep the rest going
        s_shown.state = st.state;   // screen_input needs to know whether a tune plays
        battery_tick(now);
        resume_save(now, &st);
        return;
    }
    bool first = s_refresh_all;
    s_refresh_all = false;

    if (first || strcmp(st.title, s_shown.title) != 0 || strcmp(st.artist, s_shown.artist) != 0) {
        char buf[TUNE_INDEX_MAX_TITLE + 1];
        text_for_font(buf, sizeof(buf), st.title);
        lv_label_set_text(s_title, buf);
        bool has_artist = st.artist[0] != '\0';
        layout_t lay = layout_stack(title_lines(buf, NULL), has_artist);
        lv_obj_align(s_title, LV_ALIGN_CENTER, 0, lay.title);
        lv_obj_align(s_time, LV_ALIGN_CENTER, 0, lay.time);
        lv_obj_align(s_sub, LV_ALIGN_CENTER, 0, lay.sub);
        lv_obj_align(s_auto_name, LV_ALIGN_CENTER, 0, lay.time);
        lv_obj_align(s_auto_what, LV_ALIGN_CENTER, 0, lay.sub);
        if (has_artist) {
            char a[TUNE_INDEX_MAX_ARTIST + 1];
            text_for_font(a, sizeof(a), st.artist);
            lv_label_set_text(s_artist, a);
            lv_obj_align(s_artist, LV_ALIGN_CENTER, 0, lay.artist);
            lv_obj_clear_flag(s_artist, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_artist, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (first || st.icon != s_shown.icon || st.colour != s_shown.colour || st.heard != s_shown.heard ||
        strcmp(st.image, s_shown.image) != 0) {
        // Tune theme: its picture with a ring in its colour, or its icon in its colour.
        if (s_icon) {
            char glyph[5];
            text_utf8(st.icon, glyph);
            lv_label_set_text(s_icon, st.icon ? glyph : "");
            lv_obj_set_style_text_color(s_icon, lv_color_hex(st.colour), 0);
        }
        s_pic_pin[0] = st.image[0] ? st.heard : -1;
        const lv_img_dsc_t *pic = st.image[0] ? pic_get(st.heard, st.image) : NULL;
        pic_show(s_icon, s_pic, s_pic_ring, pic, st.colour);
        // Paused: the bars sit on the picture (or icon), on a dark disc so they show on anything.
        lv_obj_set_style_bg_opa(s_pause_bg, pic ? LV_OPA_60 : LV_OPA_70, 0);
    }
    bool paused = st.state == PLAYER_PAUSED || st.state == PLAYER_ENDED;
    if (first || paused != (s_shown.state == PLAYER_PAUSED || s_shown.state == PLAYER_ENDED)) {
        if (paused) {
            lv_obj_clear_flag(s_pause, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_pause_bg, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_pause, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_pause_bg, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (first || st.elapsed_ms / 1000u != s_shown.elapsed_ms / 1000u) {
        char buf[16];
        text_mmss(buf, sizeof(buf), st.elapsed_ms);
        lv_label_set_text(s_time, buf);
    }
    bool tune_changed = first || st.tune_id != s_shown.tune_id || st.speed_count != s_shown.speed_count ||
                        st.total_ms != s_shown.total_ms || st.set != s_shown.set;
    bool speed_changed = tune_changed || st.speed != s_shown.speed;
    if (tune_changed) {
        timeline_build(&st);
    }
    timeline_show(st.speed, st.elapsed_ms);

    // The line under the time: the current speed's name in its colour, or the volume while setting it.
    // Knob mode "seek": "Volume n" during the hold window. Knob mode "volume": "Volume n" for VOLUME_MODE_MS after
    // a change, and "Seek" during the hold window.
    bool hold = volume_mode_active(&s_vol_mode, now);
    bool vol = s_knob_mode == KNOB_TURN_VOLUME
                   ? !hold && s_volume_changed_ms && now - s_volume_changed_ms < VOLUME_MODE_MS
                   : hold;
    bool seek_hint = s_knob_mode == KNOB_TURN_VOLUME && hold;
    bool auto_hint = !vol && !seek_hint && s_auto_changed_ms && now - s_auto_changed_ms < AUTO_HINT_MS;
    int32_t volume_shown = vol ? s_volume : seek_hint ? -3 : auto_hint ? -10 - s_autoplay : -1;
    if (volume_shown != shown_volume || speed_changed) {
        shown_volume = volume_shown;
        if (vol) {
            lv_obj_set_style_text_color(s_sub, COL_VOLUME, 0);
            lv_label_set_text_fmt(s_sub, "Volume %d", (int)s_volume);
        } else if (seek_hint) {
            lv_obj_set_style_text_color(s_sub, COL_VOLUME, 0);
            lv_label_set_text(s_sub, "Turn to seek");
        } else if (auto_hint) {
            // The mode's name, and under it what will actually play (only the start speed of each tune).
            static const char *const k_name[] = {"Auto-play off", "Play in order", "Shuffle", "Repeat"};
            const char *sp = speed_pref_name(s_start_speed);
            lv_label_set_text(s_auto_name, k_name[s_autoplay % AUTOPLAY_COUNT]);
            switch (s_autoplay) {
            case AUTOPLAY_NEXT:
                lv_label_set_text_fmt(s_auto_what, "each tune at %s, one after another", sp);
                break;
            case AUTOPLAY_SHUFFLE:
                lv_label_set_text_fmt(s_auto_what, "each tune at %s, in random order", sp);
                break;
            case AUTOPLAY_REPEAT:
                lv_label_set_text(s_auto_what, "this speed, over and over");
                break;
            default:
                lv_label_set_text(s_auto_what, "stops at the end of this tune");
                break;
            }
        } else {
            const char *name = speed_name(st.speed, st.speed_count);
            lv_obj_set_style_text_color(s_sub, speed_colour(st.speed, st.speed_count), 0);
            if (name) {
                lv_label_set_text(s_sub, name);   // "" for a single-speed tune
            } else {
                lv_label_set_text_fmt(s_sub, "Speed %u", (unsigned)st.speed + 1u);
            }
        }
    }
    // While the auto-play hint shows, it takes the place of the time and the speed name.
    lv_obj_t *const hint[] = {s_auto_name, s_auto_what}, *const normal[] = {s_time, s_sub};
    for (int k = 0; k < 2; k++) {
        if (auto_hint) {
            lv_obj_clear_flag(hint[k], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(normal[k], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(hint[k], LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(normal[k], LV_OBJ_FLAG_HIDDEN);
        }
    }
    static int shown_auto = -1;
    if (first || shown_auto != s_autoplay) {   // Off: the "next" symbol, dim; else that mode's symbol in the accent
        shown_auto = s_autoplay;
        static const char *const k_sym[] = {LV_SYMBOL_NEXT, LV_SYMBOL_NEXT, LV_SYMBOL_SHUFFLE, LV_SYMBOL_LOOP};
        lv_label_set_text(s_auto_icon, k_sym[s_autoplay % AUTOPLAY_COUNT]);
        lv_obj_set_style_text_color(s_auto_icon, s_autoplay == AUTOPLAY_OFF ? COL_HINT : COL_ACCENT, 0);
    }
    s_shown = st;

    if (s_spk_open) {
        spk_refresh();
    }
    if (s_set_open) {
        set_refresh();
    }

    battery_tick(now);

    // Boot: light the screen only once it shows the tune (or an error), so there's no flash of an empty or white
    // screen. Draw the frame now, then fade the backlight in.
    if (!s_revealed && ((st.state != PLAYER_IDLE && st.title[0]) || now - s_start_ms >= REVEAL_TIMEOUT_MS)) {
        s_revealed = true;
        lv_refr_now(NULL);
        bsp_backlight_fade_in(FADE_IN_MS, bright_duty(s_bright));
        ESP_LOGI(TAG, "screen on at %u ms after boot (%s)", (unsigned)esp_log_timestamp(),
                 st.state != PLAYER_IDLE ? "tune shown" : "timeout");
        title_check_fit(st.tune_count);
    }

    resume_save(now, &st);
}

// ---- building the screens -----------------------------------------------------------------------------------
static lv_obj_t *ring(lv_obj_t *parent)
{
    lv_obj_t *r = lv_arc_create(parent);
    lv_obj_set_size(r, BSP_LCD_H_RES - 8, BSP_LCD_V_RES - 8);
    lv_obj_center(r);
    lv_arc_set_rotation(r, 270);
    lv_arc_set_bg_angles(r, 0, 360);
    lv_obj_remove_style(r, NULL, LV_PART_KNOB);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_CLICKABLE);   // an arc is a draggable slider by default
    lv_obj_set_style_arc_width(r, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_width(r, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(r, COL_RING_BG, LV_PART_MAIN);
    lv_obj_set_style_arc_color(r, COL_ACCENT, LV_PART_INDICATOR);
    return r;
}

static void build_battery(void)
{
    s_batt = plain(s_scr);
    lv_obj_set_size(s_batt, 25, 12);
    lv_obj_align(s_batt, LV_ALIGN_CENTER, 0, -157);
    lv_obj_t *body = plain(s_batt);
    lv_obj_set_size(body, 22, 12);
    lv_obj_set_style_border_width(body, 1, 0);
    lv_obj_set_style_border_color(body, COL_BATT, 0);
    lv_obj_set_style_border_opa(body, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(body, 3, 0);
    lv_obj_t *nub = plain(s_batt);
    lv_obj_set_size(nub, 2, 4);
    lv_obj_set_pos(nub, 23, 4);
    lv_obj_set_style_bg_color(nub, COL_BATT, 0);
    lv_obj_set_style_bg_opa(nub, LV_OPA_COVER, 0);
    s_batt_fill = plain(body);
    lv_obj_set_size(s_batt_fill, 2, 8);
    lv_obj_set_pos(s_batt_fill, 1, 1);
    lv_obj_set_style_radius(s_batt_fill, 1, 0);
    lv_obj_set_style_bg_opa(s_batt_fill, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_batt, LV_OBJ_FLAG_HIDDEN);   // until the first reading, and while on USB
}

static void build_timeline(void)
{
    // A full-screen layer for the ring (not clickable: taps on the band round the edge come from home_tap).
    s_tl = plain(s_scr);
    lv_obj_set_size(s_tl, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_center(s_tl);
    for (uint8_t i = 0; i < TUNE_INDEX_MAX_MARKERS; i++) {
        lv_obj_t *a = lv_arc_create(s_tl);
        lv_obj_set_size(a, BSP_LCD_H_RES - 8, BSP_LCD_V_RES - 8);   // where the old ring was: 170..176 px
        lv_obj_center(a);
        lv_arc_set_rotation(a, 270);
        lv_obj_remove_style(a, NULL, LV_PART_KNOB);
        lv_obj_clear_flag(a, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(a, TL_WIDTH, LV_PART_MAIN);
        lv_obj_set_style_arc_width(a, TL_WIDTH, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(a, true, LV_PART_MAIN);
        lv_obj_set_style_arc_rounded(a, true, LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(a, LV_OPA_30, LV_PART_MAIN);   // unplayed: dim
        lv_obj_set_style_arc_opa(a, LV_OPA_TRANSP, LV_PART_INDICATOR);
        lv_obj_add_flag(a, LV_OBJ_FLAG_HIDDEN);
        s_tl_seg[i] = a;
    }
    for (uint8_t i = 0; i < TUNE_INDEX_MAX_MARKERS; i++) {   // after the arcs, so drawn on top of them
        lv_obj_t *n = plain(s_tl);
        lv_obj_set_size(n, 4, 4);
        lv_obj_set_style_radius(n, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(n, COL_BG, 0);
        lv_obj_set_style_bg_opa(n, LV_OPA_COVER, 0);
        lv_obj_add_flag(n, LV_OBJ_FLAG_HIDDEN);
        s_tl_notch[i] = n;
    }
}

static void build_pause(void)
{
    s_pause_bg = plain(s_scr);   // under the bars when they sit on a picture
    lv_obj_set_size(s_pause_bg, 48, 48);
    lv_obj_set_style_radius(s_pause_bg, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_pause_bg, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_pause_bg, LV_OPA_TRANSP, 0);
    lv_obj_align(s_pause_bg, LV_ALIGN_CENTER, 0, PIC_Y);
    lv_obj_add_flag(s_pause_bg, LV_OBJ_FLAG_HIDDEN);
    s_pause = plain(s_scr);   // two rounded bars, shown while paused
    lv_obj_set_size(s_pause, 18, 20);
    lv_obj_align(s_pause, LV_ALIGN_CENTER, 0, PIC_Y);
    for (int i = 0; i < 2; i++) {
        lv_obj_t *bar = plain(s_pause);
        lv_obj_set_size(bar, 6, 20);
        lv_obj_set_pos(bar, (lv_coord_t)(i * 12), 0);
        lv_obj_set_style_radius(bar, 2, 0);
        lv_obj_set_style_bg_color(bar, COL_TEXT, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    }
    lv_obj_add_flag(s_pause, LV_OBJ_FLAG_HIDDEN);
}

static void build_list(void)
{
    s_list = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_size(s_list, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(s_list, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);

    s_list_arc = ring(s_list);

    s_col = lv_obj_create(s_list);
    lv_obj_remove_style_all(s_col);
    lv_obj_set_size(s_col, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_center(s_col);
    lv_obj_set_flex_flow(s_col, LV_FLEX_FLOW_ROW);   // side by side: swipe left/right between tunes, up = back
    lv_obj_set_scroll_dir(s_col, LV_DIR_HOR);
    lv_obj_set_scroll_snap_x(s_col, LV_SCROLL_SNAP_CENTER);
    lv_obj_add_flag(s_col, LV_OBJ_FLAG_SCROLL_ONE);   // one tune per flick
    lv_obj_set_scrollbar_mode(s_col, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_col, col_event, LV_EVENT_ALL, NULL);
    lv_obj_move_foreground(s_list_arc);   // the ring stays on top of the pages
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_HIDDEN);
}

void ui_start(int32_t volume)
{
    s_volume = volume;
    battery_init(&s_battery);
    s_start_ms = s_input_ms = lv_tick_get();
    knob_seek_init(&s_seek);
    uint32_t id, ms;
    bool set;
    uint32_t lib;
    if (settings_resume(&id, &ms, &set, &lib)) {
        resume_saver_init(&s_saver, lv_tick_get(), id ^ lib, ms, set);   // don't rewrite what NVS already holds
    }
    s_start_speed = settings_u8(SETTING_DEF_SPEED, SPEED_PREF_DEFAULT) % SPEED_PREF_COUNT;
    s_knob_mode = settings_u8(SETTING_KNOB_MODE, KNOB_TURN_SEEKS) % KNOB_MODE_COUNT;
    s_bright = settings_u8(SETTING_BRIGHT, BRIGHT_DEFAULT) % BRIGHT_LEVELS;
    s_autoplay = settings_u8(SETTING_AUTOPLAY, AUTOPLAY_OFF) % AUTOPLAY_COUNT;
    player_task_set_start_speed(s_start_speed);
    player_task_set_autoplay(s_autoplay);
    ESP_LOGI(TAG, "settings: start speed %s, knob turn = %s, brightness %u %%, auto-play %s",
             speed_pref_name(s_start_speed), s_knob_mode == KNOB_TURN_VOLUME ? "volume" : "seek",
             (unsigned)bright_percent(s_bright), autoplay_name(s_autoplay));
    if (!bsp_display_lock(-1)) {
        return;
    }
    s_scr = lv_scr_act();
    lv_obj_set_style_bg_color(s_scr, COL_BG, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);   // touches on it: home_touch_poll

    // Pure black; the timeline ring round the edge.
    for (int i = 0; i < PIC_CACHE; i++) {
        s_pics[i].tune = -1;
    }
    build_timeline();
    s_pic = pic_img(s_scr);   // under the battery and pause bars
    s_pic_ring = pic_ring(s_scr);
    build_battery();
    build_pause();
#if UI_HAVE_ICONS
    s_icon = label(s_scr, UI_FONT_ICON, COL_ACCENT, ICON_Y);
#endif
    s_title = title_label(s_scr);
    s_artist = label(s_scr, UI_FONT_SMALL, COL_DIM, 0);   // placed under the title by ui_refresh
    lv_obj_set_width(s_artist, TITLE_W);
    lv_label_set_long_mode(s_artist, LV_LABEL_LONG_DOT);
    lv_obj_add_flag(s_artist, LV_OBJ_FLAG_HIDDEN);
    s_time = label(s_scr, UI_FONT_TIME, COL_TEXT, 0);   // placed by ui_refresh (layout_stack)
    s_sub = label(s_scr, UI_FONT_SMALL, COL_DIM, 0);
    s_auto_name = label(s_scr, UI_FONT_TEXT, COL_ACCENT, 0);   // the auto-play hint (ui_refresh places and shows it)
    s_auto_what = label(s_scr, UI_FONT_SMALL, COL_TEXT, 0);
    lv_obj_set_width(s_auto_what, TITLE_W);
    lv_label_set_long_mode(s_auto_what, LV_LABEL_LONG_DOT);
    lv_obj_add_flag(s_auto_name, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_auto_what, LV_OBJ_FLAG_HIDDEN);
    // Auto-play button (drawing only; home_tap handles its area): the mode's symbol.
    s_auto_btn = plain(s_scr);
    lv_obj_set_size(s_auto_btn, AUTO_BTN_W, 24);
    lv_obj_align(s_auto_btn, LV_ALIGN_CENTER, 0, AUTO_BTN_Y);
    s_auto_icon = lv_label_create(s_auto_btn);
    lv_obj_set_style_text_font(s_auto_icon, &lv_font_montserrat_20, 0);
    lv_label_set_text(s_auto_icon, "");
    lv_obj_center(s_auto_icon);

    pick_build_layer();
    build_list();
    set_build();
    spk_build();

    lv_timer_t *refresh = lv_timer_create(ui_refresh, UI_REFRESH_MS, NULL);
    lv_timer_ready(refresh);   // first run right away
    lv_timer_create(controls_poll, CONTROLS_MS, NULL);
    bsp_display_unlock();
    ESP_LOGI(TAG, "fonts: %s", UI_FOLD_ACCENTS ? "built-in ASCII (accents folded; run tools/gen_fonts.sh)"
                                                : "Latin-1 (fadas)");
}

// ---- sync mode screen (./sync-tunes writing the SD card): nothing else runs --------------------------------------
static lv_obj_t *s_sync_pct;

void ui_sync_start(void)
{
    if (!bsp_display_lock(-1)) {
        return;
    }
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_label_set_text(label(scr, UI_FONT_TEXT, COL_ACCENT, -30), "Syncing tunes");
    s_sync_pct = label(scr, UI_FONT_TEXT, COL_TEXT, 10);
    lv_label_set_text(label(scr, UI_FONT_SMALL, COL_DIM, 60), "Keep the cable plugged in");
    bsp_display_unlock();
    bsp_backlight_fade_in(FADE_IN_MS, 255);
}

void ui_sync_progress(int percent)
{
    if (!s_sync_pct || !bsp_display_lock(100)) {
        return;
    }
    if (percent < 0) {
        lv_label_set_text(s_sync_pct, "");
    } else {
        lv_label_set_text_fmt(s_sync_pct, "%d%%", percent);
    }
    bsp_display_unlock();
}
