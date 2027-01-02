/*
 * mOS shell — internal shared declarations.
 *
 * Everything in this component runs LVGL on the single "mos_ui" task. Public
 * entry points may be called from other tasks; they post to the shell queue and
 * return, and the UI task performs the LVGL work.
 *
 * Visual rules live in docs/DESIGN.md: 1-bit ink on paper, hairlines, inversion
 * for selection, radii 6 (tiles) / 10 (cards), type-led, no shadows, no colour,
 * no animation.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"
#include "mos_api.h"
#include "mos_audio.h"
#include "mos_hal.h"
#include "mos_shell.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- layout --
 * docs/DESIGN.md layout constants, 684x1216 portrait.
 *
 * Home layout (A/B/C) is a runtime setting: "display.home_variant" 0|1|2,
 * cycleable in Settings. MOS_HOME_VARIANT (default 0 = A, the phone home) seeds
 * the first run; W34 also migrates a value persisted before the default changed
 * (display.home_variant.default_v2) once. After that the persisted value wins.
 * All three layouts are compiled into the image.
 */
#ifndef MOS_HOME_VARIANT
#define MOS_HOME_VARIANT 0 /* 0 = A: pure grid (the phone home) */
#endif
#define MOS_HOME_VARIANT_KEY   "display.home_variant"
#define MOS_HOME_VARIANT_COUNT 3

#define MOS_SB_H        44    /* status line height, hairline under        */
#define MOS_MARGIN      32    /* screen margin                             */
#define MOS_GRID_COLS   4
#define MOS_ICON_SZ     80    /* home tile                                 */
#define MOS_ICON_R      6     /* tile radius (DESIGN: 2-6)                 */
#define MOS_LABEL_H     34    /* 28 px label line box                      */
#define MOS_ROW_PITCH   150   /* icon + label + air                        */
#define MOS_GRID_TOP    64    /* absolute y of the first grid row          */
#define MOS_PINNED_ICON 80    /* bare icons, no strip; 80 px so art is 1:1  */
#define MOS_PINNED_GAP  24    /* bottom margin under the pinned row        */
#define MOS_CARD_R      10    /* card radius                               */
#define MOS_READING_CARD_H 148 /* continue-reading card (home B / shade)   */
#define MOS_TILE_R      6
#define MOS_RECENT_H    120   /* variant C: caption + 64 px icons           */
#define MOS_PER_PAGE_MAX 32
#define MOS_MAX_APPS    64

/* ----------------------------------------------------------------- fonts --
 * Bundled, renamed LVGL faces (assets/README.md): captions 24, labels/body 28,
 * titles and numerals 36, plus a 30 px 1-bit symbol font.
 */
LV_FONT_DECLARE(mos_font_16);
LV_FONT_DECLARE(mos_font_20);
LV_FONT_DECLARE(mos_font_24);
LV_FONT_DECLARE(mos_font_28);
LV_FONT_DECLARE(mos_font_36);
LV_FONT_DECLARE(mos_icon_30);

const lv_font_t* mos_font_small(void);   /* 16 px, only for tiny side notes  */
const lv_font_t* mos_font_caption(void); /* 24 px, captions, values         */
const lv_font_t* mos_font_body(void);    /* 28 px, labels, list rows        */
const lv_font_t* mos_font_title(void);   /* 36 px, page titles, numerals    */
const lv_font_t* mos_font_icon(void);    /* 30 px 1-bit symbol font         */
const lv_font_t* mos_font_for_size(int32_t px);

/* The one on-screen keyboard (shell_keyboard.c). Every screen and the app
 * show_keyboard() ABI create it here, so all text entry looks and types the same. */
#define MOS_KB_PAD    4   /* outer padding and key gap, px */
#define MOS_KB_HEIGHT 500 /* four rows of ~118 px keys */
lv_obj_t* mos_keyboard_create(lv_obj_t* parent);
bool mos_keyboard_lit_key(const lv_obj_t* kb, uint32_t* id); /* the typed key still shown dark */
static inline int32_t mos_keyboard_height(int32_t parent_h) {
    /* Never more than 45% of a short parent, so the field stays visible. */
    const int32_t cap = parent_h > 0 ? parent_h * 45 / 100 : MOS_KB_HEIGHT;
    return MOS_KB_HEIGHT < cap ? MOS_KB_HEIGHT : cap;
}

/* ----------------------------------------------------------------- theme -- */

/** Transparent, non-scrollable, non-clickable container. */
lv_obj_t* mos_obj(lv_obj_t* parent);
/** Text label with the given font, black, no padding. */
lv_obj_t* mos_label(lv_obj_t* parent, const char* text, const lv_font_t* font);
/** White field with a 1 px black hairline (DESIGN: hairlines, not borders). */
void mos_card_style(lv_obj_t* obj, int32_t radius, int32_t border);
/** Tile used by app icons (radius 6, hairline). */
void mos_tile_style(lv_obj_t* obj, int32_t radius, int32_t border);
/** Inverted (black field, white text) — selection/emphasis in Mos. */
void mos_invert(lv_obj_t* obj, bool on);

/**
 * Symbol glyph for an app, matched on id/name keywords. Returns NULL when
 * there is no match or the font lacks the glyph; callers then fall back to the
 * app's initial letter.
 */
const char* mos_icon_glyph(const char* id, const char* name);

/**
 * Artwork from the app package (`<apps_root>/<id>/icon.mosic`, else
 * `assets/icon.mosic`). Returns a cached LVGL I1 descriptor owned by the shell
 * (valid until mos_icons_reset()), or NULL when the app has no decodable icon.
 * UI task only.
 */
const lv_image_dsc_t* mos_icon_for_app(const char* id);
const lv_image_dsc_t* mos_icon_for_firmware(const char* id);
void mos_home_firmware_result(bool busy, const char* message);
/** Free every cached icon. Destroy the tiles that use them first. */
void mos_icons_reset(void);
/** Number of icons currently cached (0..32); diagnostics only. */
int mos_icons_cached(void);
/* Icon lookups that went to the SD card since the last call (timing log). */
int mos_icons_take_disk_reads(void);

/* ------------------------------------------------------------- ui / chrome -- */

lv_obj_t* mos_ui_screen(void);
void mos_ui_build_chrome(lv_obj_t* screen);

/* Called every few seconds (and after state changes): clock, battery icons. */
void mos_ui_refresh_chrome(void);

/* Runs `fn(arg)` on a short-lived worker task (its own stack, below the UI
 * priority) and deletes the task when fn returns. Hand-off state to the UI
 * task via an atomic release/acquire pair; the worker must never touch LVGL. */
typedef void (*mos_shell_worker_fn)(void* arg);
bool mos_shell_worker_start(mos_shell_worker_fn fn, const char* name, uint32_t stack, void* arg);
/* Transient text where the time sits ("Installing..."); NULL restores it. */
void mos_ui_set_status(const char* text);
void mos_ui_toast(const char* text);
void mos_ui_toast_hold(const char* text);
void mos_ui_toast_release(void);
void mos_ui_toastf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
/* Non-blocking dialog; the answer arrives as MOS_EVENT_SUBMIT with int* data. */
void mos_ui_dialog(const char* title, const char* body, bool confirm,
                   mos_event_cb cb, void* ctx);
bool mos_ui_dialog_active(void);
void mos_ui_dialog_dismiss(void);
/* Close the open dialog (BACK key); answer is delivered to the callback. */
void mos_ui_dialog_answer(int answer);

/* ----------------------------------------------------------------- home -- */

void mos_home_build(lv_obj_t* screen);
void mos_home_show(bool show);
void mos_home_refresh(void);      /* reload app list and rebuild tiles */
void mos_home_page(int delta);
void mos_home_update_clock(void);

/**
 * Home layout, 0 = grid, 1 = grid + continue-reading card, 2 = grid + recent
 * row. mos_home_variant() reads the persisted setting (seeded by MOS_HOME_VARIANT
 * on first run). mos_home_set_variant() persists and rebuilds the home screen in
 * place; call it on the UI task (the Settings row does).
 */
int mos_home_variant(void);
/** Layout currently built into the home screen (in-memory truth, even if the
 *  settings store refuses the write). */
int mos_home_current_variant(void);
void mos_home_set_variant(int variant);
const char* mos_home_variant_name(int variant); /* "Grid" / "Reading card" / "Recent row" */

/* The "continue reading" card is one implementation shared by home variant B
 * and the notifications shade (W34). The data comes from the reader.* settings
 * the Reader app writes; build once, refresh in place. */
typedef struct {
    lv_obj_t* card;
    lv_obj_t* title;
    lv_obj_t* detail;
    lv_obj_t* fill;
    int32_t width;
} mos_reading_card_t;

/** True when the Reader has a book open (title/chapter/percent filled in). */
bool mos_shell_reading_state(char* title, size_t title_cap, char* chapter, size_t chapter_cap,
                             int32_t* percent);
/** Builds the card at (x, y); `width` is the card width in px. The click opens
 *  the Reader (and closes an open shade first). */
void mos_shell_reading_card_build(mos_reading_card_t* card, lv_obj_t* parent, int32_t x, int32_t y,
                                  int32_t width);
/** Refreshes title/detail/progress in place; no repaint when nothing changed. */
void mos_shell_reading_card_refresh(mos_reading_card_t* card);

/* ------------------------------------------------------------- settings -- */

void mos_settings_build(lv_obj_t* screen);
void mos_settings_show(bool show);
void mos_settings_refresh(void);
bool mos_settings_visible(void);
/** Close a Settings sub-page (app details or removal confirmation). Returns
 *  true when it consumed BACK; false means the caller should leave Settings. */
bool mos_settings_back(void);
bool mos_camera_open(const char* id);
void mos_camera_close(void);
bool mos_camera_visible(void);

/* Native Reader (components/reader engine + shell screens). The product is
 * called mReader; keep internal ids and reader.* settings keys as "reader" so
 * the library and saved progress survive the branding. */
#define MOS_READER_NAME "mReader"
bool mos_shell_reader_open(void);
bool mos_shell_reader_back(void);
bool mos_shell_reader_visible(void);
bool mos_shell_reader_home_key(void);
const lv_image_dsc_t* mos_shell_reader_card_art(void);
/* While a book page is showing, the bottom keys and sideways swipes turn
 * pages. turn returns false (and does nothing) when they should not. */
bool mos_shell_reader_can_turn(void);
bool mos_shell_reader_turn(bool next);
void mos_shell_reader_close(void);

/* Built-in Web must be pulled from the shell archive on device. */
bool mos_shell_web_open(void);
/* Search these words with the chosen engine when Web next opens. */
void mos_shell_web_search(const char* words);
bool mos_shell_web_visible(void);
void mos_shell_web_close(void);
void mos_shell_web_show_links(void);
void mos_shell_web_load_url(const char* url);
void mos_shell_web_poll(void);
void mos_settings_open_firmware(void);
/* Add app picker (local package catalog on the SD card). */
void mos_addapp_open(void);
bool mos_addapp_close(void);
bool mos_addapp_visible(void);
/* shell_update.c tells an open Add app page that an update check finished. */
void mos_addapp_update_done(void);

/* Wi-Fi app update checks (shell_update.c): automatic on Wi-Fi, 30 s after
 * boot and daily; Add app starts one with mos_update_ui_check_now(). */
/* Settings > Software update (shell_swupdate.c). close() refuses while an
 * install runs (returns true: the key is consumed). */
void mos_swupdate_open(void);
bool mos_swupdate_close(void);
bool mos_swupdate_visible(void);
void mos_swupdate_boot_report(void);

void mos_update_ui_init(void);
bool mos_update_ui_check_now(void);
bool mos_update_ui_busy(void);
void mos_wifi_open(void);
bool mos_wifi_visible(void);
bool mos_wifi_close(void);

/* Headphones page (shell_bluetooth.c): find and connect through the audio chip. */
void mos_bluetooth_open(void);
bool mos_bluetooth_visible(void);
bool mos_bluetooth_close(void);
const char* mos_bluetooth_state_text(void); /* "Off" / "On" / "Connected" */

/* Transfer page (services/fileshare + services/usbdisk). Closing it never
 * stops either transport. */
void mos_transfer_open(void);
bool mos_transfer_close(void);
bool mos_transfer_visible(void);
/* "Off" / "Network" / "USB active" / "USB waiting" — for the control centre. */
void mos_transfer_status(char* out, size_t cap);
const char* mos_wifi_state_text(void);
bool mos_wifi_connected(void);
bool mos_screen_asleep(void);
void mos_screen_wake(void);
void mos_screen_sleep(void);
/* Replace whatever is shown with the page that stays on the unpowered panel. */
void mos_screen_show_off(bool battery_empty);
/* shell_power.c: auto-sleep, auto power-off and the power-key hold. UI task. */
void mos_shell_power_input(void);
void mos_shell_power_poll(void);
bool mos_shell_powering_off(void);
/* shell_cable.c: commands over the USB cable. UI task. */
void mos_shell_cable_poll(void);
bool mos_shell_cable_connected(void); /* to a computer, not a charger */
bool mos_side_key(mos_hal_key_id_t key);
/* Input task: turns presses and releases into what the shell acts on. Pass NULL
 * between events, so a hold is seen while the button is still down. */
bool mos_side_gesture(const mos_hal_key_t* key, uint32_t now_ms, mos_hal_key_id_t* out);
bool mos_volume_touch(const mos_hal_touch_t* ev);
void mos_shade_sleep_light(bool asleep);
void mos_shade_light_button(bool always_on);
int mos_volume_step(int delta);

/* ------------------------------------------------------------------- app -- */

/** Create/clear the container apps draw into (below the status line). */
lv_obj_t* mos_shell_app_root(void);
void mos_shell_app_show(void);
void mos_shell_app_hide(void);
/** Most recently opened apps, newest first; returns how many were written. */
int mos_shell_recent_apps(char ids[][48], int max);

/* --------------------------------------------------------------- display -- */

int  mos_display_init(void);
void mos_display_start(void);
void mos_display_request_full(void);     /* next panel flush = FULL/GC16 */
/* Shell screen change: fast partial, or FULL when ghosting cleanup is due. */
void mos_display_request_transition(void);
/* ABI display_refresh(): repaint the screen and submit with `mode`. */
void mos_display_request_refresh(mos_hal_refresh_t mode);
/* ABI display_refresh(): apply `mode` to the next commit (no repaint). */
void mos_display_set_refresh_mode(mos_hal_refresh_t mode);
/* Render a changed sleep page now, and ask whether it reached the panel. */
void mos_display_sleep_redraw(void);
bool mos_display_sleep_drawn(void);
void mos_display_lock(void);
void mos_display_unlock(void);
bool mos_display_on_ui_task(void);
lv_display_t* mos_display_get(void);
/** Focus group owned by the open app (buttons/text areas join it). */
lv_group_t* mos_input_app_group(void);
/** Feed one LVGL key code into the keypad indev (HAL keys, BLE keyboard). */
void mos_input_push_key(uint32_t lv_key);
/** Drop the in-flight pointer press without a click. Used when the shell takes
 *  a drag over (a top-edge shade gesture) after LVGL saw its DOWN. */
void mos_input_cancel_gesture(void);
/** Point the keypad indev at a focus group (NULL restores the app group; the
 *  shade keeps no LVGL focus group, see mos_shell_shade_key_group()). UI task
 *  only. */
void mos_input_set_keypad_group(lv_group_t* group);

/* -------------------------------------------------------- navigation/state -- */

typedef enum {
    MOS_UI_HOME = 0,
    MOS_UI_SETTINGS,
    MOS_UI_APP,
} mos_ui_mode_t;

mos_ui_mode_t mos_shell_mode(void);
void mos_shell_set_mode(mos_ui_mode_t mode);
void mos_shell_back(void);       /* BACK key behaviour */
void mos_shell_show_settings(void);
/** Drain queued cross-task requests; returns true when work was done. */
bool mos_shell_pump(void);

/* ------------------------------------------------------- system overlays -- */

/* Creates the overlay focus group and (in test builds) the simulated call.
 * Called once from mos_shell_start() after the display exists. */
void mos_shell_overlay_init(void);

/* UI-thread entry points; the public mos_shell_overlay_*() wrappers post here. */
void mos_shell_overlay_show_now(mos_shell_overlay_t kind, const char* name, const char* number);
void mos_shell_overlay_hide_now(void);
void mos_shell_overlay_on_event(mos_shell_event_t kind, const char* payload);

/* Consume a hardware key while an overlay is visible. Returns true when the
 * overlay handled it (HOME/BACK specially; nothing leaks to the app). */
bool mos_shell_overlay_handle_key(mos_hal_key_id_t id);
/* True while a call overlay owns the input (ringing or in call). */
bool mos_shell_overlay_captures_input(void);

/* ---------------------------------------------------------------- shades --
 * Top-edge pull-down sheets (W34): notifications/reading and control centre.
 * The layer lives on lv_layer_top() under the call overlay, so an app cannot
 * draw over it. The gesture is detected from raw HAL touch events before LVGL
 * sees them; everything else runs on the UI task.
 */
void mos_shell_shade_init(void); /* once, after the display exists */
void mos_shell_shade_show_now(mos_shell_shade_t kind);
void mos_shell_shade_hide_now(void);
/* Call overlay owns input: stop control-centre polls while it is up, and
 * refresh/restart them when it releases the screen. */
void mos_shell_shade_overlay_active_changed(bool active);
void mos_shade_notify_now(const char* title, const char* body, const char* app_id);

/** Consume a hardware key while a shade is visible. Returns true when it was
 *  handled (BACK closes, HOME closes and returns home, everything else is
 *  swallowed so nothing leaks to the app). */
bool mos_shell_shade_handle_key(mos_hal_key_id_t id);

/** Raw touch filter. Returns true when the shell consumed the event (the
 *  caller must not feed it to the LVGL pointer indev). */
bool mos_shell_shade_touch(const mos_hal_touch_t* ev, int32_t width, int32_t height);

/** Focus group of the open shade. Always NULL today: the sheet is touch-first,
 *  keys are swallowed by mos_shell_shade_handle_key(), and avoiding a group
 *  keeps the keypad focus ring off the first tile. */
lv_group_t* mos_shell_shade_key_group(void);

/* Audio/telephony hooks (workstreams W20/W24). Weak: the overlay logs and
 * keeps working when they are absent, so the call flow is testable on a
 * SIM-less build. Contract and sequence: README.md, "Call interruption policy".
 *
 * The first three match os/interfaces/mos_audio.h exactly (W20), so they
 * resolve with no adapter once that component is in the image:
 *
 *   mos_audio_pause()           pause the audiobook, keep file + position;
 *                               returns 0 only when something was playing
 *   mos_audio_resume()          resume at the remembered position
 *   mos_audio_amp_source()      MOS_SHELL_AMP_* (P06: BT chip vs cellular);
 *                               the two values mirror mos_audio_amp_source_t
 *                               without a hard include, so the shell builds
 *                               before W20 lands
 *
 * Still requested from W20/W24 (no equivalent API yet):
 *
 *   mos_audio_ring_start/stop   ringtone through the normal speaker path
 *   mos_audio_call_mute/speaker in-call toggles (mic mute / loudspeaker)
 *   mos_telephony_answer/decline/hangup  AT+ATA / AT+ATH through the modem
 *   mos_hal_vibrate(ms)         vibration motor, non-blocking
 */
#define MOS_SHELL_AMP_BT       0 /* mirrors MOS_AUDIO_AMP_BT        */
#define MOS_SHELL_AMP_CELLULAR 1 /* mirrors MOS_AUDIO_AMP_CELLULAR  */

extern int mos_audio_pause(void) __attribute__((weak));
extern int mos_audio_resume(void) __attribute__((weak));
extern int mos_audio_amp_source(mos_audio_amp_source_t source) __attribute__((weak));
extern int mos_audio_ring_start(void) __attribute__((weak));
extern void mos_audio_ring_stop(void) __attribute__((weak));
extern int mos_audio_call_mute(bool muted) __attribute__((weak));
extern int mos_audio_call_speaker(bool on) __attribute__((weak));
extern bool mos_telephony_answer(void) __attribute__((weak));
extern bool mos_telephony_hangup(void) __attribute__((weak));
extern bool mos_telephony_decline(void) __attribute__((weak));
extern void mos_hal_vibrate(uint32_t ms) __attribute__((weak));

/* ---------------------------------------------------------------- abi ui -- */

void mos_shell_abi_init(void);
const struct mos_api* mos_shell_abi_group(void);

#ifdef __cplusplus
}
#endif
