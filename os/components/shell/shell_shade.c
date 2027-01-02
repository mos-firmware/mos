/*
 * Mos shell — the two top-edge shades (W34): notifications/reading and the
 * control centre.
 *
 * Both are system surfaces on lv_layer_top(): above the screen and therefore
 * above the app container, and outside the app ABI (an app has no handle and
 * cannot draw over them). The call overlay (shell_overlay.c) moves itself to
 * the foreground when it appears, so a call always wins; while it is up this
 * module refuses to open a shade and the raw-touch filter stays out of the way.
 *
 * The gesture is ours, not the app's:
 *
 *   raw DOWN in the status bar (top 44 px)        -> tap arms a shade
 *   Swipe down from the top edge (top 90 px), on Home and in apps alike,
 *   for controls. Taps stay split: left notifications, right controls.
 *   a shade is a sheet anchored to the top; swipe up / tap outside / BACK
 *   closes it. While it is open every raw touch is either routed to the sheet
 *   or swallowed, every key is swallowed, and the app underneath gets nothing.
 *
 * No animation. Opening and closing each ask for one PARTIAL commit; the sheet
 * is attached to the top and covers only its own height, so the panel diff
 * stays local (FULL is not requested). A 1-bit display cannot dim the backdrop;
 * the scrim is a hatched ink edge under the sheet plus a click-absorbing full
 * screen root, not a grey wash (docs/DESIGN.md forbids grey in the UI).
 *
 * Everything here runs on the "mos_ui" task; the public mos_shell_shade_*()
 * wrappers in mos_shell.c post to the shell queue from other tasks.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"

#include "mos_audio.h"
#include "mos_audio_session.h"
#include "mos_cellular.h"
#include "mos_fileshare.h"
#include "mos_net.h"
#include "mos_runtime.h"
#include "mos_services.h"
#include "mos_usbdisk.h"
#include "shell_internal.h"
#include "mos_placement.h"

static const char* TAG = "mos_shell.shade";

/* --------------------------------------------------------------- hooks ----
 * Optional services. Weak like the W31 audio hooks: the shade still opens and
 * shows "Unavailable" (or "No modem") when a component is not in the image.
 * Signatures are copied from the owners' headers so the symbols bind as soon
 * as the components are linked.
 */
extern int mos_net_wifi_status(mos_net_wifi_status_t* out) __attribute__((weak));
extern int mos_net_wifi_connect_stored(void) __attribute__((weak));
extern int mos_net_wifi_disconnect(void) __attribute__((weak));
extern bool mos_cellular_available(void) __attribute__((weak));
extern int mos_cellular_status(mos_cellular_status_t* out) __attribute__((weak));
extern int mos_cellular_set_enabled(bool on) __attribute__((weak));
extern int mos_audio_status(mos_audio_status_t* out) __attribute__((weak));
extern int mos_audio_route(mos_audio_chip_route_t route) __attribute__((weak));
extern int mos_audio_volume(int percent) __attribute__((weak));
/* Service-owned session hooks (P1-03a); weak so old images still open the
 * control centre with an honest "Unavailable" state and disabled controls. */
extern mos_result_t mos_audio_session_get(mos_audio_session_t* out, uint32_t out_size)
    __attribute__((weak));
extern int mos_audio_session_pause(void) __attribute__((weak));
extern int mos_audio_session_resume(void) __attribute__((weak));
extern int mos_audio_session_stop(void) __attribute__((weak));
extern int mos_audio_session_seek(uint32_t position_ms) __attribute__((weak));
/* Owned-queue hooks (P1-03c); weak so an old/P1-03a image without a queue
 * keeps the honest "unsupported" caption and offers no fake transport. */
extern int mos_audio_session_next(void) __attribute__((weak));
extern int mos_audio_session_prev(void) __attribute__((weak));
extern mos_result_t mos_audio_session_queue_info(mos_audio_queue_info_t* out, uint32_t out_size)
    __attribute__((weak));

/* ---------------------------------------------------------------- state -- */

/* Declared before the notification ring: an arriving note rebuilds an open
 * notifications sheet. */
static mos_shell_shade_t s_kind = MOS_SHELL_SHADE_NONE;

/* ------------------------------------------------------------- geometry -- */

#define SH_TOP_ZONE     90 /* a drag may start this close to the top        */
#define SH_DRAG_MIN     60 /* travel that opens / closes                   */
#define SH_HEADER_H     96
#define SH_FOOTER_H     58
#define SH_GRIP_W       64
#define SH_GRIP_H       6
#define SH_SCRIM_H      16
#define SH_TOGGLE_H     92
#define SH_STEP_H       60
#define SH_NOTE_H       88
#define SH_NOTES_SHOWN  4
#define SH_TOGGLE_GAP   16

#define NOTE_MAX        16
#define NOTE_TITLE_LEN  64
#define NOTE_BODY_LEN   128
#define NOTE_APP_LEN    32

static int32_t panel_w(void) {
    int32_t w = 684, h = 0;
    mos_hal_display_size(&w, &h);
    return w;
}

static int32_t panel_h(void) {
    int32_t w = 0, h = 1216;
    mos_hal_display_size(&w, &h);
    return h;
}

static int32_t iabs32(int32_t v) { return v < 0 ? -v : v; }

/* ---------------------------------------------------------------- notes -- */

typedef struct {
    char title[NOTE_TITLE_LEN];
    char body[NOTE_BODY_LEN];
    char app[NOTE_APP_LEN];
    int64_t at;
} note_t;

static MOS_PSRAM_BSS note_t s_notes[NOTE_MAX]; /* newest first */
static int s_note_count;

static void note_time(const note_t* note, char* out, size_t cap) {
    out[0] = '\0';
    if (!note || note->at <= 0) return;
    time_t t = (time_t)note->at;
    struct tm local;
    if (localtime_r(&t, &local)) strftime(out, cap, "%H:%M", &local);
}

void mos_shade_notify_now(const char* title, const char* body, const char* app_id) {
    if (!title || !title[0]) return;

    if (s_note_count < NOTE_MAX) s_note_count++;
    for (int i = s_note_count - 1; i > 0; --i) s_notes[i] = s_notes[i - 1];
    memset(&s_notes[0], 0, sizeof(s_notes[0]));
    snprintf(s_notes[0].title, sizeof(s_notes[0].title), "%s", title);
    snprintf(s_notes[0].body, sizeof(s_notes[0].body), "%s", body ? body : "");
    snprintf(s_notes[0].app, sizeof(s_notes[0].app), "%s", app_id ? app_id : "system");
    s_notes[0].at = mos_svc_time();

    ESP_LOGI(TAG, "notification: %s (%s)", s_notes[0].title, s_notes[0].app);
    if (s_kind == MOS_SHELL_SHADE_NOTIFICATIONS) {
        mos_shell_shade_show_now(MOS_SHELL_SHADE_NOTIFICATIONS); /* rebuild in place */
    }
}

/* ---------------------------------------------------------------- state -- */

static lv_obj_t* s_root;
static lv_obj_t* s_sheet;
static int32_t s_sheet_h;
static lv_timer_t* s_value_timer;
static lv_timer_t* s_bt_timer;
static char s_bt_text[96];
static bool s_bt_on;
static bool s_logged_frontlight;

/* Now-playing card (P1-03b). The snapshot has 768 bytes of owned arrays, so
 * the UI task keeps one static scratch copy instead of nesting it on the
 * stack in build/poll/click paths. Only the UI task touches it. */
#define SH_NP_CARD_H   292
#define SH_NP_POLL_MS  1000
#define SH_NP_SKIP_MS  30000u
/* The card shows position in 10 s buckets. The poll still reads the snapshot
 * every second so state/title changes appear promptly, but an e-ink repaint is
 * requested only when a visible bucket changes. */
#define SH_NP_POS_BUCKET_MS 10000u
static mos_audio_session_t s_np_snap;
static lv_timer_t* s_np_timer;
static lv_obj_t* s_np_card;
static lv_obj_t* s_np_source;
static lv_obj_t* s_np_state;
static lv_obj_t* s_np_title;
static lv_obj_t* s_np_time;
static lv_obj_t* s_np_detail;
static lv_obj_t* s_np_play_btn;
static lv_obj_t* s_np_stop_btn;
static lv_obj_t* s_np_back_btn;
static lv_obj_t* s_np_fwd_btn;
static lv_obj_t* s_np_prev_btn;
static lv_obj_t* s_np_next_btn;
static lv_obj_t* s_np_queue_note;
static mos_audio_queue_info_t s_np_queue;
static bool s_np_queue_supported;
static int32_t s_np_title_width;
static char s_np_action[80];
static char s_np_title_buf[160];
static bool s_overlay_active;

/* Frontlight values live in settings; the HAL has no getter of its own. */
static int s_light_pct;
static int s_last_light = 50;
static int s_warm_pct = 30;
static bool s_light_ok = true;

static void shade_rebuild(void);
static void np_stop_timer(void);

/* Gesture state, driven by raw HAL events in shell_display.c. */
typedef enum {
    G_IDLE = 0,
    G_STATUS_TAP,  /* down in the status bar, opening on up               */
    G_TOP_DRAG,    /* down in the top zone, forwarded while it decides    */
    G_OPEN_WAIT,   /* drag passed the threshold; open on release          */
    G_SHEET,       /* down inside the open sheet, forwarded to LVGL       */
    G_OUTSIDE,     /* down outside the sheet: tap = close                 */
    G_CLOSE_WAIT,  /* swipe up inside the sheet; close on release         */
} gesture_t;

static gesture_t s_gesture = G_IDLE;
static int32_t s_x0;
static int32_t s_y0;
static mos_shell_shade_t s_side;

/* --------------------------------------------------------------- helpers -- */

static void hairline(lv_obj_t* parent, int32_t x, int32_t y, int32_t w) {
    lv_obj_t* line = mos_obj(parent);
    lv_obj_set_pos(line, x, y);
    lv_obj_set_size(line, w, 1);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
}

static lv_obj_t* shade_button(lv_obj_t* parent, const char* text, int32_t x, int32_t y, int32_t w,
                              int32_t h, bool filled, bool enabled, lv_event_cb_t cb, void* user) {
    lv_obj_t* b = mos_obj(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    mos_card_style(b, MOS_TILE_R, 1);
    if (filled) lv_obj_set_style_bg_color(b, lv_color_black(), 0);
    if (enabled) {
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    } else {
        lv_obj_clear_flag(b, LV_OBJ_FLAG_CLICKABLE);
    }

    lv_obj_t* l = mos_label(b, text, mos_font_body());
    if (filled) lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);
    return b;
}

/* Inverted when on, hairline when off: the same grammar as Settings. */
static lv_obj_t* toggle_tile(lv_obj_t* parent, const char* title, const char* value, bool on, bool enabled,
                             lv_event_cb_t cb, void* user, int32_t x, int32_t y, int32_t w, int32_t h) {
    lv_obj_t* b = mos_obj(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    mos_card_style(b, MOS_CARD_R, 1);
    if (on) lv_obj_set_style_bg_color(b, lv_color_black(), 0);
    if (enabled) {
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    } else {
        lv_obj_clear_flag(b, LV_OBJ_FLAG_CLICKABLE);
    }

    lv_obj_t* t = mos_label(b, title, mos_font_body());
    lv_obj_set_pos(t, 18, 16);
    lv_obj_t* v = mos_label(b, value, mos_font_caption());
    lv_obj_set_pos(v, 18, 52);
    lv_obj_set_width(v, w - 36);
    lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_DOTS);
    if (on) {
        lv_obj_set_style_text_color(t, lv_color_white(), 0);
        lv_obj_set_style_text_color(v, lv_color_white(), 0);
    }
    return b;
}

/* label on the left, value and -/+ buttons on the right; one hairline row. */
static lv_obj_t* step_row(lv_obj_t* parent, const char* label, const char* value, bool enabled,
                          lv_event_cb_t minus_cb, lv_event_cb_t plus_cb, int32_t x, int32_t y,
                          int32_t w) {
    lv_obj_t* row = mos_obj(parent);
    lv_obj_set_pos(row, x, y);
    lv_obj_set_size(row, w, SH_STEP_H);

    lv_obj_t* l = mos_label(row, label, mos_font_body());
    lv_obj_set_pos(l, 0, (SH_STEP_H - 34) / 2);

    const int32_t bw = 52, bh = 44;
    const int32_t plus_x = w - bw;
    const int32_t minus_x = plus_x - 8 - bw;
    lv_obj_t* v = mos_label(row, value, mos_font_caption());
    lv_obj_set_pos(v, 0, (SH_STEP_H - 30) / 2);
    lv_obj_set_width(v, minus_x - 16);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);

    shade_button(row, "-", minus_x, (SH_STEP_H - bh) / 2, bw, bh, false, enabled, minus_cb, NULL);
    shade_button(row, "+", plus_x, (SH_STEP_H - bh) / 2, bw, bh, false, enabled, plus_cb, NULL);
    return row;
}

/* ------------------------------------------------------------- sheet ----- */

static void sheet_clear(void) {
    np_stop_timer();
    if (s_bt_timer) {
        lv_timer_delete(s_bt_timer);
        s_bt_timer = NULL;
    }
    s_np_card = NULL;
    s_np_source = NULL;
    s_np_state = NULL;
    s_np_title = NULL;
    s_np_time = NULL;
    s_np_detail = NULL;
    s_np_play_btn = NULL;
    s_np_stop_btn = NULL;
    s_np_back_btn = NULL;
    s_np_fwd_btn = NULL;
    s_np_prev_btn = NULL;
    s_np_next_btn = NULL;
    s_np_queue_note = NULL;
    s_np_queue_supported = false;
    memset(&s_np_queue, 0, sizeof(s_np_queue));
    s_np_title_width = 0;
    if (!s_root) return;
    lv_obj_clean(s_root);
    s_sheet = NULL;
    s_sheet_h = 0;
}

static void sheet_alloc(int32_t height) {
    const int32_t w = panel_w();
    sheet_clear();

    s_sheet_h = height;
    s_sheet = mos_obj(s_root);
    lv_obj_set_pos(s_sheet, 0, 0);
    lv_obj_set_size(s_sheet, w, height);
    lv_obj_set_style_bg_color(s_sheet, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_sheet, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_sheet, 1, 0);
    lv_obj_set_style_border_color(s_sheet, lv_color_black(), 0);
    lv_obj_set_style_border_side(
        s_sheet, (lv_border_side_t)(LV_BORDER_SIDE_BOTTOM | LV_BORDER_SIDE_LEFT | LV_BORDER_SIDE_RIGHT), 0);
    lv_obj_set_style_radius(s_sheet, 0, 0);
    lv_obj_set_style_pad_all(s_sheet, 0, 0);
    lv_obj_add_flag(s_sheet, LV_OBJ_FLAG_CLICKABLE);

    /* drag handle */
    lv_obj_t* grip = mos_obj(s_sheet);
    lv_obj_set_pos(grip, (w - SH_GRIP_W) / 2, 10);
    lv_obj_set_size(grip, SH_GRIP_W, SH_GRIP_H);
    lv_obj_set_style_bg_color(grip, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(grip, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(grip, SH_GRIP_H / 2, 0);

    /* 1-bit scrim: a hatched ink edge under the sheet. A full-screen dither or
     * hatch reads as ruled paper and destroys the app underneath; DESIGN.md
     * forbids a grey wash anyway. The modal cue is this edge plus the
     * click-absorbing root, and the app below stays legible. */
    for (int32_t y = 2; y < SH_SCRIM_H; y += 4) {
        lv_obj_t* line = mos_obj(s_root);
        lv_obj_set_pos(line, 0, height + y);
        lv_obj_set_size(line, w, 1);
        lv_obj_set_style_bg_color(line, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    }
}

static void sheet_header(const char* title) {
    lv_obj_t* t = mos_label(s_sheet, title, mos_font_title());
    lv_obj_set_pos(t, MOS_MARGIN, 26);
    hairline(s_sheet, 0, SH_HEADER_H - 1, panel_w());
}

static void close_cb(lv_event_t* e) {
    (void)e;
    mos_shell_shade_hide_now();
}

static void sheet_footer(void) {
    const int32_t w = panel_w();
    hairline(s_sheet, 0, s_sheet_h - SH_FOOTER_H, w);

    lv_obj_t* hint = mos_label(s_sheet, "Swipe up or tap outside to close", mos_font_caption());
    lv_obj_set_pos(hint, MOS_MARGIN, s_sheet_h - 42);
    lv_obj_set_width(hint, w - 2 * MOS_MARGIN - 140);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_MODE_DOTS);

    shade_button(s_sheet, "Close", w - MOS_MARGIN - 116, s_sheet_h - 50, 116, 44, false, true, close_cb,
                 NULL);
}

/* -------------------------------------------------------- notifications -- */

static void note_row(int32_t index, int32_t y) {
    const note_t* note = &s_notes[index];
    const int32_t w = panel_w() - 2 * MOS_MARGIN;

    lv_obj_t* row = mos_obj(s_sheet);
    lv_obj_set_pos(row, MOS_MARGIN, y);
    lv_obj_set_size(row, w, SH_NOTE_H);

    char when[8];
    note_time(note, when, sizeof(when));

    lv_obj_t* app = mos_label(row, note->app, mos_font_caption());
    lv_obj_set_pos(app, 0, 4);
    lv_obj_set_width(app, w - 80);
    lv_label_set_long_mode(app, LV_LABEL_LONG_MODE_DOTS);

    if (when[0]) {
        lv_obj_t* t = mos_label(row, when, mos_font_caption());
        lv_obj_set_pos(t, w - 60, 4);
        lv_obj_set_width(t, 60);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_RIGHT, 0);
    }

    lv_obj_t* title = mos_label(row, note->title, mos_font_body());
    lv_obj_set_pos(title, 0, 30);
    lv_obj_set_width(title, w);
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);

    if (note->body[0]) {
        lv_obj_t* body = mos_label(row, note->body, mos_font_caption());
        lv_obj_set_pos(body, 0, 58);
        lv_obj_set_width(body, w);
        lv_label_set_long_mode(body, LV_LABEL_LONG_MODE_DOTS);
    }

    hairline(row, 0, SH_NOTE_H - 1, w);
}

static void build_notifications(void) {
    const int32_t w = panel_w();
    const int32_t content_w = w - 2 * MOS_MARGIN;
    const int shown = s_note_count > SH_NOTES_SHOWN ? SH_NOTES_SHOWN : s_note_count;
    const int extra = s_note_count > shown ? 38 : 0;

    int32_t h = SH_HEADER_H + 8 + MOS_READING_CARD_H + 18;
    h += shown > 0 ? shown * SH_NOTE_H : 104;
    h += extra + 12 + SH_FOOTER_H; /* 12 px of air above the footer rule */
    if (h > panel_h() - 24) h = panel_h() - 24;

    sheet_alloc(h);
    sheet_header("Notifications");

    mos_reading_card_t card;
    mos_shell_reading_card_build(&card, s_sheet, MOS_MARGIN, SH_HEADER_H + 8, content_w);

    int32_t y = SH_HEADER_H + 8 + MOS_READING_CARD_H + 18;
    if (s_note_count == 0) {
        lv_obj_t* none = mos_label(s_sheet, "No notifications", mos_font_title());
        lv_obj_set_pos(none, MOS_MARGIN, y);

        lv_obj_t* hint = mos_label(s_sheet, "Alerts from apps appear here.", mos_font_caption());
        lv_obj_set_pos(hint, MOS_MARGIN, y + 48);
    } else {
        for (int i = 0; i < shown; ++i) note_row(i, y + i * SH_NOTE_H);
        if (extra) {
            char more[48];
            snprintf(more, sizeof(more), "%d more notifications", s_note_count - shown);
            lv_obj_t* m = mos_label(s_sheet, more, mos_font_caption());
            lv_obj_set_pos(m, MOS_MARGIN, y + shown * SH_NOTE_H + 4);
        }
    }

    sheet_footer();
}

/* ------------------------------------------------------- control centre -- */

static bool light_apply(int pct, int warmth) {
    const int rc = mos_hal_frontlight(pct, warmth);
    if (rc != 0) {
        if (!s_logged_frontlight) {
            ESP_LOGW(TAG, "frontlight: mos_hal_frontlight(%d, %d) rc=%d", pct, warmth, rc);
            s_logged_frontlight = true;
        }
        s_light_ok = false;
    } else {
        s_light_ok = true;
        s_logged_frontlight = false;
    }
    return s_light_ok;
}

void mos_shade_sleep_light(bool asleep) {
    ESP_LOGI(TAG, "frontlight sleep=%d requested=%d", asleep, asleep ? 0 : s_light_pct);
    if (asleep) {
        if (mos_hal_frontlight(0, s_warm_pct) != 0) ESP_LOGW(TAG, "sleep light off failed");
    } else {
        light_apply(s_light_pct, s_warm_pct);
    }
}

static void light_set(int pct, int warmth) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (warmth < 0) warmth = 0;
    if (warmth > 100) warmth = 100;
    if (light_apply(pct, warmth)) {
        s_light_pct = pct;
        s_warm_pct = warmth;
        bool saved = mos_svc_settings_set_int("display.frontlight", s_light_pct);
        if (s_light_pct > 0) s_last_light = s_light_pct;
        else if (!mos_svc_settings_set_int("display.light_last", s_last_light)) saved = false;
        if (!mos_svc_settings_set_int("display.frontlight_warmth", s_warm_pct) || !saved)
            mos_ui_toast("Light changed but could not be saved");
    } else {
        mos_ui_toast("Could not change frontlight");
    }
    ESP_LOGI(TAG, "frontlight brightness=%d warmth=%d applied=%d", s_light_pct, s_warm_pct, s_light_ok);
}

static void light_stepped(int pct, int warmth) {
    light_set(pct, warmth);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
}

/* The lower side button. Changes nothing on the screen unless the sheet with the
 * light controls is open. */
void mos_shade_light_button(bool always_on) {
    const bool lit = s_light_ok && s_light_pct > 0;
    if (!(lit && always_on)) light_set(lit ? 0 : s_last_light, s_warm_pct);
    if (mos_shell_shade_kind() == MOS_SHELL_SHADE_CONTROLS) mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
}

static void light_toggle_cb(lv_event_t* e) {
    (void)e;
    if (!s_light_ok) {
        if (!light_apply(s_light_pct, s_warm_pct)) mos_ui_toast("Frontlight unavailable");
        mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
        return;
    }
    light_stepped(s_light_pct ? 0 : s_last_light, s_warm_pct);
}

static void light_minus_cb(lv_event_t* e) {
    (void)e;
    light_stepped(s_light_pct - 10, s_warm_pct);
}

static void light_plus_cb(lv_event_t* e) {
    (void)e;
    light_stepped(s_light_pct + 10, s_warm_pct);
}

static void warm_minus_cb(lv_event_t* e) {
    (void)e;
    light_stepped(s_light_pct, s_warm_pct - 10);
}

static void warm_plus_cb(lv_event_t* e) {
    (void)e;
    light_stepped(s_light_pct, s_warm_pct + 10);
}

static int wifi_value(char* out, size_t cap, bool* on, bool* available) {
    out[0] = '\0';
    *on = false;
    *available = false;
    if (!mos_net_wifi_status) {
        snprintf(out, cap, "Unavailable");
        return -1;
    }
    mos_net_wifi_status_t st;
    memset(&st, 0, sizeof(st));
    if (mos_net_wifi_status(&st) != 0) {
        snprintf(out, cap, "Unavailable");
        return -1;
    }
    *available = true;
    switch (st.state) {
        case MOS_NET_WIFI_CONNECTED:
            *on = true;
            snprintf(out, cap, "%s", st.ssid[0] ? st.ssid : st.ip);
            break;
        case MOS_NET_WIFI_CONNECTING:
            *on = true;
            snprintf(out, cap, "Connecting");
            break;
        case MOS_NET_WIFI_RETRYING:
            *on = true;
            snprintf(out, cap, "Retrying");
            break;
        case MOS_NET_WIFI_FAILED:
            snprintf(out, cap, "Needs setup");
            break;
        default:
            snprintf(out, cap, "Off");
            break;
    }
    return st.state;
}

/* Wi-Fi/cellular state changes arrive asynchronously; one delayed rebuild lets
 * the tile show "Connected"/"Online" without a per-second poll. */
static void value_refresh_cb(lv_timer_t* timer) {
    (void)timer;
    s_value_timer = NULL;
    if (s_kind == MOS_SHELL_SHADE_CONTROLS) {
        shade_rebuild();
        mos_display_request_refresh(MOS_HAL_REFRESH_PARTIAL);
    }
}

static void schedule_value_refresh(void) {
    if (s_value_timer) lv_timer_delete(s_value_timer);
    s_value_timer = lv_timer_create(value_refresh_cb, 1800, NULL);
    if (s_value_timer) lv_timer_set_repeat_count(s_value_timer, 1);
}

static void wifi_toggle_cb(lv_event_t* e) {
    (void)e;
    bool on = false, available = false;
    char value[64];
    int state = wifi_value(value, sizeof(value), &on, &available);
    int rc = 0;
    if (available && !on && (state == MOS_NET_WIFI_FAILED || !mos_net_wifi_has_credentials())) {
        mos_shell_shade_hide_now();
        mos_wifi_open();
        return;
    }
    if (on) {
        if (mos_net_wifi_disconnect) rc = mos_net_wifi_disconnect();
    } else if (mos_net_wifi_connect_stored) {
        rc = mos_net_wifi_connect_stored();
    } else {
        available = false;
    }
    if (rc != 0 && !on) {
        ESP_LOGW(TAG, "wifi toggle rc=%d (no stored network or service not ready)", rc);
        mos_shell_shade_hide_now();
        mos_wifi_open();
        return;
    }
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    schedule_value_refresh();
}

static void cell_value(char* out, size_t cap, bool* on, bool* available) {
    out[0] = '\0';
    *on = false;
    *available = false;
    if (!mos_cellular_available || !mos_cellular_status) {
        snprintf(out, cap, "Unavailable");
        return;
    }
    mos_cellular_status_t st;
    memset(&st, 0, sizeof(st));
    if (mos_cellular_status(&st) != 0) {
        snprintf(out, cap, "Unavailable");
        return;
    }
    if (st.state == MOS_CELL_STATE_DETECTING) {
        snprintf(out, cap, "Detecting");
        return;
    }
    if (st.presence == MOS_CELL_PRESENCE_UNKNOWN) {
        snprintf(out, cap, "%s",
                 st.state == MOS_CELL_STATE_ERROR ? "Modem error" : "Unavailable");
        return;
    }
    if (!mos_cellular_available() || st.presence == MOS_CELL_PRESENCE_ABSENT ||
        st.state == MOS_CELL_STATE_UNAVAILABLE) {
        snprintf(out, cap, "Wi-Fi only");
        return;
    }
    *available = true;
    *on = st.enabled && st.state != MOS_CELL_STATE_UNAVAILABLE && st.state != MOS_CELL_STATE_OFF;
    switch (st.state) {
        case MOS_CELL_STATE_OFF:
            snprintf(out, cap, "Off");
            break;
        case MOS_CELL_STATE_SIM_MISSING:
            snprintf(out, cap, "No SIM");
            break;
        case MOS_CELL_STATE_DETECTING:
            snprintf(out, cap, "Detecting");
            break;
        case MOS_CELL_STATE_STARTING:
            snprintf(out, cap, "Starting");
            break;
        case MOS_CELL_STATE_REGISTERING:
            snprintf(out, cap, "Registering");
            break;
        case MOS_CELL_STATE_ONLINE:
            if (st.operator_name[0]) {
                snprintf(out, cap, "%s", st.operator_name);
            } else if (st.rssi_dbm < 0) {
                snprintf(out, cap, "%d dBm", st.rssi_dbm);
            } else {
                snprintf(out, cap, "Online");
            }
            break;
        case MOS_CELL_STATE_ERROR:
            if (st.reason == MOS_CELL_ERR_REG_DENIED) {
                snprintf(out, cap, "Reg. denied");
            } else if (st.reason == MOS_CELL_ERR_REG_TIMEOUT) {
                snprintf(out, cap, "No service");
            } else if (st.reason == MOS_CELL_ERR_SIM) {
                snprintf(out, cap, "No SIM");
            } else {
                snprintf(out, cap, "Error");
            }
            break;
        case MOS_CELL_STATE_UNAVAILABLE:
        default:
            snprintf(out, cap, "Wi-Fi only");
            break;
    }
}

static void cell_toggle_cb(lv_event_t* e) {
    (void)e;
    bool on = false, available = false;
    char value[64];
    cell_value(value, sizeof(value), &on, &available);
    if (available && mos_cellular_set_enabled) {
        const int rc = mos_cellular_set_enabled(!on);
        if (rc != 0) ESP_LOGW(TAG, "cellular toggle rc=%d", rc);
    }
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    schedule_value_refresh();
}

static void audio_value(char* route, size_t route_cap, char* vol, size_t vol_cap, bool* bt, bool* available) {
    route[0] = '\0';
    vol[0] = '\0';
    *bt = false;
    *available = false;
    if (!mos_audio_status) {
        snprintf(route, route_cap, "Unavailable");
        snprintf(vol, vol_cap, "--");
        return;
    }
    mos_audio_status_t st;
    memset(&st, 0, sizeof(st));
    if (mos_audio_status(&st) != 0) {
        snprintf(route, route_cap, "Unavailable");
        snprintf(vol, vol_cap, "--");
        return;
    }
    *available = true;
    *bt = st.route == MOS_AUDIO_CHIP_ROUTE_BT || st.route == MOS_AUDIO_CHIP_ROUTE_BT_RECEIVE;
    const char* status;
    if (!st.ready && st.error[0]) status = "Could not switch audio";
    else if (!st.ready || st.chip_mode != st.route) status = "Switching...";
    else if (!*bt) status = "Off  /  Speaker";
    else if (st.bt_connected) status = st.bt_device[0] ? st.bt_device : "Connected";
    else status = "On  /  No device connected";
    snprintf(route, route_cap, "%s", status);
    snprintf(vol, vol_cap, "%d%%", st.volume);
}

/* The chip acknowledges mode changes and reports links asynchronously.
 * Only repaint when the visible state changes, including late connections. */
static void bt_refresh_cb(lv_timer_t* timer) {
    (void)timer;
    char text[sizeof(s_bt_text)], vol[16];
    bool bt, available;
    audio_value(text, sizeof(text), vol, sizeof(vol), &bt, &available);
    if (s_kind == MOS_SHELL_SHADE_CONTROLS && (bt != s_bt_on || strcmp(text, s_bt_text)))
        mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
}

static void audio_route_cb(lv_event_t* e) {
    (void)e;
    char route[sizeof(s_bt_text)], vol[16];
    bool bt = false, available = false;
    audio_value(route, sizeof(route), vol, sizeof(vol), &bt, &available);
    if (available && mos_audio_route) {
        if (mos_audio_route(bt ? MOS_AUDIO_CHIP_ROUTE_LOCAL : MOS_AUDIO_CHIP_ROUTE_BT) != MOS_AUDIO_OK) {
            mos_ui_toast("Audio is busy. Try again.");
            return;
        }
    }
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
}

int mos_volume_step(int delta) {
    if (!mos_audio_status || !mos_audio_volume) return -1;
    mos_audio_status_t st;
    memset(&st, 0, sizeof(st));
    if (mos_audio_status(&st) != 0) return -1;
    int v = st.volume + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (v != st.volume && mos_audio_volume(v) != MOS_AUDIO_OK) return -1;
    if (s_kind == MOS_SHELL_SHADE_CONTROLS) mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    return v;
}

static void audio_minus_cb(lv_event_t* e) {
    (void)e;
    mos_volume_step(-10);
}

static void audio_plus_cb(lv_event_t* e) {
    (void)e;
    mos_volume_step(10);
}

static void sleep_cb(lv_event_t* e) {
    (void)e;
    mos_side_key(MOS_HAL_KEY_POWER);
}

static void clean_screen_cb(lv_event_t* e) {
    (void)e;
    mos_shell_shade_hide_now();
    mos_display_request_refresh(MOS_HAL_REFRESH_CLEAN);
}

static void settings_cb(lv_event_t* e) {
    (void)e;
    mos_shell_shade_hide_now();
    mos_shell_show_settings();
}

/* Open the chooser in every state, including the offline profile. The page
 * owns USB/network start and stop actions and their handoff warnings. */
static void transfer_cb(lv_event_t* e) {
    (void)e;
    mos_shell_shade_hide_now();
    mos_transfer_open();
}

/* ------------------------------------------------------- now playing ----- */

static void np_stop_timer(void) {
    if (s_np_timer) {
        lv_timer_delete(s_np_timer);
        s_np_timer = NULL;
    }
}

static void shade_stop_timers(void) {
    np_stop_timer();
    if (s_bt_timer) {
        lv_timer_delete(s_bt_timer);
        s_bt_timer = NULL;
    }
    if (s_value_timer) {
        lv_timer_delete(s_value_timer);
        s_value_timer = NULL;
    }
}

static bool np_utf8_decode(const unsigned char* p, size_t rem, size_t* len, uint32_t* cp) {
    const unsigned char c = p[0];
    if (c < 0x80) {
        *len = 1;
        *cp = c;
        return true;
    }
    size_t n;
    uint32_t v;
    if ((c & 0xE0) == 0xC0) {
        n = 2;
        v = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        n = 3;
        v = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        n = 4;
        v = c & 0x07;
    } else {
        *len = 1;
        *cp = '?';
        return false;
    }
    if (n > rem) {
        *len = 1;
        *cp = '?';
        return false;
    }
    for (size_t i = 1; i < n; ++i) {
        const unsigned char cc = p[i];
        if ((cc & 0xC0) != 0x80) {
            *len = 1;
            *cp = '?';
            return false;
        }
        v = (v << 6) | (cc & 0x3F);
    }
    if ((n == 2 && v < 0x80) || (n == 3 && v < 0x800) || (n == 4 && v < 0x10000) ||
        v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
        *len = 1;
        *cp = '?';
        return false;
    }
    *len = n;
    *cp = v;
    return true;
}

/* Copies valid UTF-8 into dst up to max_cells display cells. Invalid bytes
 * become '?' so a snapshot can never break the label's UTF-8 invariants. */
static size_t np_copy_utf8(const char* src, char* dst, size_t cap, int max_cells, bool* truncated) {
    size_t i = 0, out = 0;
    int cells = 0;
    const size_t total = src ? strlen(src) : 0;
    if (truncated) *truncated = false;
    if (!dst || cap == 0) return 0;
    while (src && i < total) {
        size_t n = 1;
        uint32_t cp = '?';
        const bool valid = np_utf8_decode((const unsigned char*)src + i, total - i, &n, &cp);
        const int w = (cp >= 0x1100) ? 2 : 1;
        if (cells + w > max_cells || out + n + 1 > cap) {
            if (truncated) *truncated = true;
            break;
        }
        if (valid) {
            memcpy(dst + out, src + i, n);
        } else {
            dst[out] = '?';
        }
        out += n;
        cells += w;
        i += n;
    }
    dst[out] = '\0';
    return out;
}

/* Pixel-fit ellipsis at a UTF-8 boundary. The body font is 28 px; one ASCII
 * cell is ~14 px and non-ASCII is counted as two cells. LVGL DOTS remains the
 * final guard for glyphs wider than the estimate. */
static void np_title_ellipsize(const char* src, char* dst, size_t cap, int32_t avail_px) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    int cells = avail_px > 0 ? (int)(avail_px / 14) : 24;
    if (cells < 6) cells = 6;
    bool truncated = false;
    np_copy_utf8(src, dst, cap, cells, &truncated);
    if (!truncated) return;
    const size_t emoji_cap = cap > 4 ? cap - 3 : 1;
    np_copy_utf8(src, dst, emoji_cap, cells - 1, &truncated);
    const size_t used = strlen(dst);
    if (used + 3 < cap) {
        dst[used] = (char)0xE2;
        dst[used + 1] = (char)0x80;
        dst[used + 2] = (char)0xA6; /* U+2026 HORIZONTAL ELLIPSIS */
        dst[used + 3] = '\0';
    }
}

static void np_fmt_time(uint32_t ms, char* out, size_t cap) {
    const uint64_t total_s = (uint64_t)ms / 1000ull;
    const uint64_t h = total_s / 3600ull;
    const uint64_t m = (total_s / 60ull) % 60ull;
    const uint64_t s = total_s % 60ull;
    if (h) {
        snprintf(out, cap, "%llu:%02llu:%02llu", (unsigned long long)h, (unsigned long long)m,
                 (unsigned long long)s);
    } else {
        snprintf(out, cap, "%02llu:%02llu", (unsigned long long)m, (unsigned long long)s);
    }
}

static const char* np_source_text(uint32_t source) {
    switch (source) {
        case MOS_AUDIO_SOURCE_MUSIC: return "Music";
        case MOS_AUDIO_SOURCE_BOOK: return "Audiobook";
        case MOS_AUDIO_SOURCE_VOICE: return "Voice note";
        default: return "No source";
    }
}

static bool np_read_snapshot(void) {
    if (!mos_audio_session_get) return false;
    memset(&s_np_snap, 0, sizeof(s_np_snap));
    s_np_snap.struct_size = (uint32_t)sizeof(s_np_snap);
    s_np_snap.version = MOS_AUDIO_SESSION_VERSION;
    return mos_audio_session_get(&s_np_snap, (uint32_t)sizeof(s_np_snap)) == MOS_OK;
}

/* Queue capability is a native symbol presence check plus a live owned-queue
 * snapshot: an old/P1-03a image has no queue_info symbol, and a host that
 * cannot provide one reports UNSUPPORTED. No queue is ever invented. */
static bool np_read_queue_info(void) {
    s_np_queue_supported = false;
    memset(&s_np_queue, 0, sizeof(s_np_queue));
    if (!mos_audio_session_queue_info || !mos_audio_session_next || !mos_audio_session_prev) {
        return false;
    }
    s_np_queue.struct_size = (uint32_t)sizeof(s_np_queue);
    s_np_queue.version = MOS_AUDIO_QUEUE_VERSION;
    if (mos_audio_session_queue_info(&s_np_queue, (uint32_t)sizeof(s_np_queue)) != MOS_OK) {
        memset(&s_np_queue, 0, sizeof(s_np_queue));
        return false;
    }
    s_np_queue_supported = true;
    return true;
}

static void np_set_hidden(lv_obj_t* obj, bool hidden, bool* changed) {
    if (!obj) return;
    const bool cur = lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN);
    if (cur != hidden) {
        if (hidden) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
        if (changed) *changed = true;
    }
}

static void np_label_set(lv_obj_t* label, const char* text, bool* changed) {
    if (!label) return;
    const char* cur = lv_label_get_text(label);
    if (!cur || strcmp(cur, text) != 0) {
        lv_label_set_text(label, text);
        if (changed) *changed = true;
    }
}

static void np_button_set(lv_obj_t* btn, const char* text, bool enabled, bool* changed) {
    if (!btn) return;
    np_label_set(lv_obj_get_child(btn, 0), text, changed);
    const bool clickable = lv_obj_has_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    if (clickable != enabled) {
        if (enabled) {
            lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_border_opa(btn, LV_OPA_COVER, 0);
        } else {
            lv_obj_clear_flag(btn, LV_OBJ_FLAG_CLICKABLE);
            /* 1-bit has no grey: a disabled transport drops its button
             * hairline and reads as a plain label until the service allows it. */
            lv_obj_set_style_border_opa(btn, LV_OPA_TRANSP, 0);
        }
        if (changed) *changed = true;
    }
}

static bool np_apply_snapshot(bool available) {
    if (!s_np_title || !s_np_card) return false;
    bool changed = false;
    const mos_audio_session_t* st = &s_np_snap;

    char source_txt[24] = "Audio";
    char state_txt[32] = "Unavailable";
    /* pos/dur are each at most 23 chars + NUL; 23 + " / " + 23 + NUL = 50. */
    char time_txt[64] = "--:-- / --:--";
    char detail_txt[96] = "Audio service not available";
    const char* title_src = "No playback session";
    bool can_play = false, can_stop = false, can_seek = false;
    bool can_prev = false, can_next = false;
    bool show_queue_btns = false, show_queue_note = true;
    char queue_note[64] = "Next/Previous unsupported (no queue)";
    const char* pp_text = "Play";

    if (available) {
        np_read_queue_info();
        const bool busy = st->interruptions != 0;
        const bool ended = (st->flags & MOS_AUDIO_SESSION_FLAG_ENDED) != 0;
        const uint32_t state = st->state;
        snprintf(source_txt, sizeof(source_txt), "%s", np_source_text(st->source));
        switch (state) {
            case MOS_AUDIO_PLAYBACK_STARTING: snprintf(state_txt, sizeof(state_txt), "Starting..."); break;
            case MOS_AUDIO_PLAYBACK_PLAYING:
                snprintf(state_txt, sizeof(state_txt), "%s", busy ? "Playing (busy)" : "Playing");
                break;
            case MOS_AUDIO_PLAYBACK_PAUSED:
                snprintf(state_txt, sizeof(state_txt), "%s", busy ? "Paused (busy)" : "Paused");
                break;
            case MOS_AUDIO_PLAYBACK_ERROR: snprintf(state_txt, sizeof(state_txt), "Error"); break;
            case MOS_AUDIO_PLAYBACK_IDLE:
            default:
                /* ENDED is a flag on an IDLE session, not a separate observed
                 * state; say "Idle" and explain the EOF in the detail line. */
                snprintf(state_txt, sizeof(state_txt), "Idle");
                break;
        }

        if (state == MOS_AUDIO_PLAYBACK_IDLE && st->source == MOS_AUDIO_SOURCE_NONE) {
            title_src = "Nothing playing";
        } else if (st->title[0]) {
            title_src = st->title;
        } else if (state == MOS_AUDIO_PLAYBACK_IDLE && ended) {
            title_src = "Finished";
        } else {
            title_src = "Untitled";
        }

        char pos[24], dur[24];
        const uint32_t pos_bucket = (st->position_ms / SH_NP_POS_BUCKET_MS) * SH_NP_POS_BUCKET_MS;
        np_fmt_time(pos_bucket, pos, sizeof(pos));
        if (st->duration_ms > 0) {
            np_fmt_time(st->duration_ms, dur, sizeof(dur));
        } else {
            snprintf(dur, sizeof(dur), "--:--");
        }
        snprintf(time_txt, sizeof(time_txt), "%s / %s", pos, dur);

        if (state == MOS_AUDIO_PLAYBACK_ERROR) {
            snprintf(detail_txt, sizeof(detail_txt), "%s",
                     st->error[0] ? st->error : "Playback error");
        } else if (s_np_action[0]) {
            snprintf(detail_txt, sizeof(detail_txt), "%s", s_np_action);
        } else if (busy) {
            snprintf(detail_txt, sizeof(detail_txt), "Playback interrupted");
        } else if (state == MOS_AUDIO_PLAYBACK_IDLE && ended) {
            snprintf(detail_txt, sizeof(detail_txt), "Finished");
        } else {
            detail_txt[0] = '\0';
        }

        const bool pause_ok = mos_audio_session_pause != NULL;
        const bool resume_ok = mos_audio_session_resume != NULL;
        can_play = !busy && ((state == MOS_AUDIO_PLAYBACK_PLAYING && pause_ok) ||
                             (state == MOS_AUDIO_PLAYBACK_PAUSED && resume_ok));
        can_stop = mos_audio_session_stop != NULL && state != MOS_AUDIO_PLAYBACK_IDLE;
        can_seek = !busy && mos_audio_session_seek != NULL &&
                   (state == MOS_AUDIO_PLAYBACK_PLAYING || state == MOS_AUDIO_PLAYBACK_PAUSED);
        pp_text = (state == MOS_AUDIO_PLAYBACK_PLAYING) ? "Pause" : "Play";

        /* Owned-queue transport: visible only on a queue-capable host. The
         * buttons enable at an available adjacent entry (PLAYING/PAUSED/ERROR)
         * and stay disabled for an empty/one-entry queue or at a boundary. */
        show_queue_btns = s_np_queue_supported;
        if (!s_np_queue_supported) {
            snprintf(queue_note, sizeof(queue_note), "Next/Previous unsupported (no queue)");
        } else if (s_np_queue.count == 0 || s_np_queue.source != st->source) {
            snprintf(queue_note, sizeof(queue_note), "No queued tracks");
        } else {
            show_queue_note = false;
        }
        const bool queue_state = state == MOS_AUDIO_PLAYBACK_PLAYING ||
                                 state == MOS_AUDIO_PLAYBACK_PAUSED ||
                                 state == MOS_AUDIO_PLAYBACK_STARTING ||
                                 state == MOS_AUDIO_PLAYBACK_ERROR;
        const bool queue_active = s_np_queue_supported && s_np_queue.source == st->source;
        can_prev = !busy && queue_active && queue_state && s_np_queue.index > 0 &&
                   mos_audio_session_prev != NULL;
        can_next = !busy && queue_active && queue_state &&
                   s_np_queue.index + 1 < s_np_queue.count && mos_audio_session_next != NULL;
    }

    np_title_ellipsize(title_src, s_np_title_buf, sizeof(s_np_title_buf), s_np_title_width);
    np_label_set(s_np_source, source_txt, &changed);
    np_label_set(s_np_state, state_txt, &changed);
    np_label_set(s_np_title, s_np_title_buf, &changed);
    np_label_set(s_np_time, time_txt, &changed);
    np_label_set(s_np_detail, detail_txt, &changed);
    np_button_set(s_np_play_btn, pp_text, can_play, &changed);
    np_button_set(s_np_stop_btn, "Stop", can_stop, &changed);
    np_button_set(s_np_back_btn, "Back 30s", can_seek, &changed);
    np_button_set(s_np_fwd_btn, "Fwd 30s", can_seek, &changed);
    np_set_hidden(s_np_prev_btn, !show_queue_btns, &changed);
    np_set_hidden(s_np_next_btn, !show_queue_btns, &changed);
    np_set_hidden(s_np_queue_note, !show_queue_note, &changed);
    np_label_set(s_np_queue_note, queue_note, &changed);
    np_button_set(s_np_prev_btn, "Prev", can_prev, &changed);
    np_button_set(s_np_next_btn, "Next", can_next, &changed);
    return changed;
}

static void np_after_action(int rc) {
    if (rc == MOS_AUDIO_OK) {
        s_np_action[0] = '\0';
    } else if (rc == MOS_AUDIO_EBUSY) {
        snprintf(s_np_action, sizeof(s_np_action), "Audio is busy. Try again.");
    } else {
        snprintf(s_np_action, sizeof(s_np_action), "Could not control playback.");
    }
    const bool ok = np_read_snapshot();
    const bool changed = np_apply_snapshot(ok);
    if (changed) mos_display_request_refresh(MOS_HAL_REFRESH_PARTIAL);
}

static uint32_t np_seek_target(bool forward, uint32_t position_ms, uint32_t duration_ms) {
    const uint64_t skip = (uint64_t)SH_NP_SKIP_MS;
    uint64_t target;
    if (forward) {
        target = (uint64_t)position_ms + skip;
        if (duration_ms > 0 && target > (uint64_t)duration_ms) target = (uint64_t)duration_ms;
        if (target > (uint64_t)UINT32_MAX) target = (uint64_t)UINT32_MAX;
    } else {
        target = (uint64_t)position_ms > skip ? (uint64_t)position_ms - skip : 0;
    }
    if (duration_ms > 0 && target > (uint64_t)duration_ms) target = (uint64_t)duration_ms;
    return (uint32_t)target;
}

static void np_play_pause_cb(lv_event_t* e) {
    (void)e;
    if (!mos_audio_session_get) return;
    if (!np_read_snapshot()) {
        np_after_action(MOS_AUDIO_ENOTREADY);
        return;
    }
    if (s_np_snap.interruptions != 0) {
        np_after_action(MOS_AUDIO_EBUSY);
        return;
    }
    int rc = MOS_AUDIO_EINVAL;
    if (s_np_snap.state == MOS_AUDIO_PLAYBACK_PLAYING && mos_audio_session_pause) {
        rc = mos_audio_session_pause();
    } else if (s_np_snap.state == MOS_AUDIO_PLAYBACK_PAUSED && mos_audio_session_resume) {
        rc = mos_audio_session_resume();
    }
    np_after_action(rc);
}

static void np_stop_cb(lv_event_t* e) {
    (void)e;
    if (!mos_audio_session_stop) return;
    if (!np_read_snapshot()) {
        np_after_action(MOS_AUDIO_ENOTREADY);
        return;
    }
    const int rc = mos_audio_session_stop();
    np_after_action(rc);
}

static void np_seek_common(bool forward) {
    if (!mos_audio_session_seek || !mos_audio_session_get) return;
    if (!np_read_snapshot()) {
        np_after_action(MOS_AUDIO_ENOTREADY);
        return;
    }
    if (s_np_snap.interruptions != 0) {
        np_after_action(MOS_AUDIO_EBUSY);
        return;
    }
    if (s_np_snap.state != MOS_AUDIO_PLAYBACK_PLAYING &&
        s_np_snap.state != MOS_AUDIO_PLAYBACK_PAUSED) {
        return;
    }
    const uint32_t target = np_seek_target(forward, s_np_snap.position_ms, s_np_snap.duration_ms);
    const int rc = mos_audio_session_seek(target);
    np_after_action(rc);
}

static void np_back_cb(lv_event_t* e) {
    (void)e;
    np_seek_common(false);
}

static void np_fwd_cb(lv_event_t* e) {
    (void)e;
    np_seek_common(true);
}

static void np_queue_common(bool next) {
    if (!mos_audio_session_get) return;
    if (!np_read_snapshot()) {
        np_after_action(MOS_AUDIO_ENOTREADY);
        return;
    }
    if (s_np_snap.interruptions != 0) {
        np_after_action(MOS_AUDIO_EBUSY);
        return;
    }
    if (!np_read_queue_info() || s_np_queue.source != s_np_snap.source) {
        return; /* no owned queue on this host: the control is not offered */
    }
    int rc = MOS_AUDIO_EUNSUPPORTED;
    if (next) {
        if (mos_audio_session_next) rc = mos_audio_session_next();
    } else {
        if (mos_audio_session_prev) rc = mos_audio_session_prev();
    }
    np_after_action(rc);
}

static void np_prev_cb(lv_event_t* e) {
    (void)e;
    np_queue_common(false);
}

static void np_next_cb(lv_event_t* e) {
    (void)e;
    np_queue_common(true);
}

static void np_poll_cb(lv_timer_t* timer) {
    (void)timer;
    if (s_kind != MOS_SHELL_SHADE_CONTROLS || !s_root || !s_np_title) {
        np_stop_timer();
        return;
    }
    if (mos_shell_overlay_captures_input()) {
        shade_stop_timers();
        return;
    }
    if (!mos_audio_session_get) {
        shade_stop_timers();
        return;
    }
    const bool ok = np_read_snapshot();
    if (ok && !s_np_snap.interruptions) s_np_action[0] = '\0';
    const bool changed = np_apply_snapshot(ok);
    if (changed) mos_display_request_refresh(MOS_HAL_REFRESH_PARTIAL);
}

static void np_start_poll(void) {
    if (s_np_timer || s_kind != MOS_SHELL_SHADE_CONTROLS || !mos_audio_session_get ||
        s_overlay_active || mos_shell_overlay_captures_input())
        return;
    s_np_timer = lv_timer_create(np_poll_cb, SH_NP_POLL_MS, NULL);
}

static void build_now_playing(int32_t y) {
    const int32_t content_w = panel_w() - 2 * MOS_MARGIN;
    lv_obj_t* cap = mos_label(s_sheet, "NOW PLAYING", mos_font_caption());
    lv_obj_set_pos(cap, MOS_MARGIN, y);
    y += 36;

    s_np_card = mos_obj(s_sheet);
    lv_obj_set_pos(s_np_card, MOS_MARGIN, y);
    lv_obj_set_size(s_np_card, content_w, SH_NP_CARD_H);
    mos_card_style(s_np_card, MOS_CARD_R, 1);

    const int32_t pad = 16;
    const int32_t inner_w = content_w - 2 * pad;
    s_np_title_width = inner_w;

    s_np_source = mos_label(s_np_card, "", mos_font_caption());
    lv_obj_set_pos(s_np_source, pad, 10);
    lv_obj_set_width(s_np_source, inner_w / 2);
    lv_label_set_long_mode(s_np_source, LV_LABEL_LONG_MODE_DOTS);

    s_np_state = mos_label(s_np_card, "", mos_font_caption());
    lv_obj_set_pos(s_np_state, pad + inner_w / 2, 10);
    lv_obj_set_width(s_np_state, inner_w - inner_w / 2);
    lv_obj_set_style_text_align(s_np_state, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(s_np_state, LV_LABEL_LONG_MODE_DOTS);

    s_np_title = mos_label(s_np_card, "", mos_font_body());
    lv_obj_set_pos(s_np_title, pad, 40);
    lv_obj_set_width(s_np_title, inner_w);
    lv_label_set_long_mode(s_np_title, LV_LABEL_LONG_MODE_DOTS);

    s_np_time = mos_label(s_np_card, "", mos_font_caption());
    lv_obj_set_pos(s_np_time, pad, 74);
    lv_obj_set_width(s_np_time, inner_w);
    lv_label_set_long_mode(s_np_time, LV_LABEL_LONG_MODE_DOTS);

    s_np_detail = mos_label(s_np_card, "", mos_font_caption());
    lv_obj_set_pos(s_np_detail, pad, 102);
    lv_obj_set_width(s_np_detail, inner_w);
    lv_label_set_long_mode(s_np_detail, LV_LABEL_LONG_MODE_DOTS);

    const int32_t gap = 12;
    const int32_t bw = (inner_w - 3 * gap) / 4;
    int32_t bx = pad;
    /* shade_button() only wires a callback when the button starts enabled.
     * These four start disabled until a snapshot says otherwise, so bind the
     * callback here; np_button_set() later toggles only the CLICKABLE flag. */
    s_np_back_btn = shade_button(s_np_card, "Back 30s", bx, 136, bw, 56, false, false, NULL, NULL);
    lv_obj_add_event_cb(s_np_back_btn, np_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_border_opa(s_np_back_btn, LV_OPA_TRANSP, 0);
    bx += bw + gap;
    s_np_play_btn = shade_button(s_np_card, "Play", bx, 136, bw, 56, false, false, NULL, NULL);
    lv_obj_add_event_cb(s_np_play_btn, np_play_pause_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_border_opa(s_np_play_btn, LV_OPA_TRANSP, 0);
    bx += bw + gap;
    s_np_stop_btn = shade_button(s_np_card, "Stop", bx, 136, bw, 56, false, false, NULL, NULL);
    lv_obj_add_event_cb(s_np_stop_btn, np_stop_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_border_opa(s_np_stop_btn, LV_OPA_TRANSP, 0);
    bx += bw + gap;
    s_np_fwd_btn = shade_button(s_np_card, "Fwd 30s", bx, 136, bw, 56, false, false, NULL, NULL);
    lv_obj_add_event_cb(s_np_fwd_btn, np_fwd_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_border_opa(s_np_fwd_btn, LV_OPA_TRANSP, 0);

    /* Owned-queue transport: hidden until the host reports queue support and
     * enabled only at an available adjacent owned entry. */
    const int32_t qbw = (inner_w - gap) / 2;
    s_np_prev_btn = shade_button(s_np_card, "Prev", pad, 200, qbw, 56, false, false, NULL, NULL);
    lv_obj_add_event_cb(s_np_prev_btn, np_prev_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_border_opa(s_np_prev_btn, LV_OPA_TRANSP, 0);
    s_np_next_btn = shade_button(s_np_card, "Next", pad + qbw + gap, 200, qbw, 56, false, false, NULL, NULL);
    lv_obj_add_event_cb(s_np_next_btn, np_next_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_border_opa(s_np_next_btn, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(s_np_prev_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_np_next_btn, LV_OBJ_FLAG_HIDDEN);

    s_np_queue_note = mos_label(s_np_card, "Next/Previous unsupported (no queue)", mos_font_caption());
    lv_obj_set_pos(s_np_queue_note, pad, 264);
    lv_obj_set_width(s_np_queue_note, inner_w);
    lv_label_set_long_mode(s_np_queue_note, LV_LABEL_LONG_MODE_DOTS);

    s_np_action[0] = '\0';
    const bool ok = np_read_snapshot();
    np_apply_snapshot(ok);
    /* Recording and transient read failures have no overlay-dismiss event.
     * Keep observing while visible, even when the first snapshot failed. */
    np_start_poll();
}

static void build_controls(void) {
    const int32_t w = panel_w();
    const int32_t content_w = w - 2 * MOS_MARGIN;
    const int32_t third = (content_w - 2 * SH_TOGGLE_GAP) / 3;

    const int32_t h = SH_HEADER_H + 12 /* header */ + SH_TOGGLE_H + 24 + 36 + SH_NP_CARD_H + 16 +
                      SH_STEP_H + 2 * SH_STEP_H + 16 + 36 + SH_TOGGLE_H + 8 + SH_STEP_H + 24 + 84 + 12 +
                      SH_FOOTER_H;
    sheet_alloc(h);
    sheet_header("Control centre");

    /* radios: Wi-Fi, cellular and transfer in one row (the phone grammar) */
    char wifi[64], cell[64], transfer[32];
    bool wifi_on = false, wifi_ok = false, cell_on = false, cell_ok = false;
    wifi_value(wifi, sizeof(wifi), &wifi_on, &wifi_ok);
    cell_value(cell, sizeof(cell), &cell_on, &cell_ok);
    mos_transfer_status(transfer, sizeof(transfer));
    const bool transfer_on = strcmp(transfer, "Off") != 0;

    int32_t y = SH_HEADER_H + 12;
    toggle_tile(s_sheet, "Wi-Fi", wifi, wifi_on, wifi_ok && (mos_net_wifi_status != NULL), wifi_toggle_cb,
                NULL, MOS_MARGIN, y, third, SH_TOGGLE_H);
    toggle_tile(s_sheet, "Cellular", cell, cell_on, cell_ok, cell_toggle_cb, NULL,
                MOS_MARGIN + third + SH_TOGGLE_GAP, y, third, SH_TOGGLE_H);
    toggle_tile(s_sheet, "Transfer", transfer, transfer_on, true, transfer_cb, NULL,
                MOS_MARGIN + 2 * (third + SH_TOGGLE_GAP), y, third, SH_TOGGLE_H);
    y += SH_TOGGLE_H + 24;

    build_now_playing(y);
    y += 36 + SH_NP_CARD_H + 16;

    /* Rendering the sheet must never switch on the lamp. */

    lv_obj_t* cap = mos_label(s_sheet, "Frontlight", mos_font_body());
    lv_obj_set_pos(cap, MOS_MARGIN, y + 10);
    shade_button(s_sheet, !s_light_ok ? "Retry" : s_light_pct ? "Turn off" : "Turn on",
                 w - MOS_MARGIN - 176, y, 176, 54, s_light_ok && s_light_pct > 0, true, light_toggle_cb, NULL);
    y += SH_STEP_H;

    char cool[16], warm[16];
    snprintf(cool, sizeof(cool), "%d%%", s_light_pct);
    snprintf(warm, sizeof(warm), "%d%%", s_warm_pct);
    step_row(s_sheet, "Brightness", cool, s_light_ok, light_minus_cb, light_plus_cb, MOS_MARGIN, y, content_w);
    hairline(s_sheet, MOS_MARGIN, y + SH_STEP_H - 1, content_w);
    y += SH_STEP_H;
    step_row(s_sheet, "Warmth", warm, s_light_ok, warm_minus_cb, warm_plus_cb, MOS_MARGIN, y, content_w);
    y += SH_STEP_H + 16;

    /* audio: route tile, then volume */
    char vol[16];
    bool audio_ok = false;
    audio_value(s_bt_text, sizeof(s_bt_text), vol, sizeof(vol), &s_bt_on, &audio_ok);

    cap = mos_label(s_sheet, "AUDIO", mos_font_caption());
    lv_obj_set_pos(cap, MOS_MARGIN, y);
    y += 36;

    toggle_tile(s_sheet, "Bluetooth audio", s_bt_text, s_bt_on, audio_ok && mos_audio_route,
                audio_route_cb, NULL, MOS_MARGIN, y, content_w, SH_TOGGLE_H);
    if (audio_ok) s_bt_timer = lv_timer_create(bt_refresh_cb, 1200, NULL);
    y += SH_TOGGLE_H + 8;
    step_row(s_sheet, "Volume", vol, audio_ok && mos_audio_volume != NULL, audio_minus_cb, audio_plus_cb,
             MOS_MARGIN, y, content_w);
    y += SH_STEP_H + 24;

    shade_button(s_sheet, "Sleep", MOS_MARGIN, y, third, 84, false, true, sleep_cb, NULL);
    shade_button(s_sheet, "Clean screen", MOS_MARGIN + third + SH_TOGGLE_GAP, y, third, 84,
                 false, true, clean_screen_cb, NULL);
    shade_button(s_sheet, "Settings", MOS_MARGIN + 2 * (third + SH_TOGGLE_GAP), y, third, 84,
                 true, true, settings_cb, NULL);

    sheet_footer();
}

/* ---------------------------------------------------------------- build -- */

static void shade_rebuild(void) {
    if (!s_root) return;
    if (s_kind == MOS_SHELL_SHADE_NOTIFICATIONS) {
        build_notifications();
    } else if (s_kind == MOS_SHELL_SHADE_CONTROLS) {
        build_controls();
    }
    /* No LVGL focus group: the sheet is touch-first and BACK is handled by
     * mos_shell_shade_handle_key(). That also keeps the keypad's focus ring off
     * the first tile, which would read as a selection on a touch screen. */
}

/* ---------------------------------------------------------------- layer -- */

static void layer_delete_cb(lv_event_t* e);

static void layer_prepare(void) {
    const int32_t w = panel_w();
    const int32_t h = panel_h();
    if (!s_root) {
        s_root = mos_obj(lv_layer_top());
        lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_root, layer_delete_cb, LV_EVENT_DELETE, NULL);
    }
    lv_obj_move_foreground(s_root);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_size(s_root, w, h);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_radius(s_root, 0, 0);
}

/* ----------------------------------------------------------------- api --- */

void mos_shell_shade_init(void) {
    /* The frontlight has no getter and the HAL boots dark; reapply the saved
     * level once so the device comes up as it was left. 0 (unset) stays off. */
    int32_t pct = mos_svc_settings_get_int("display.frontlight", 0);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    const int32_t warmth = mos_svc_settings_get_int("display.frontlight_warmth", 30);
    s_light_pct = (int)pct;
    s_last_light = pct > 0 ? (int)pct : mos_svc_settings_get_int("display.light_last", 50);
    if (s_last_light < 1 || s_last_light > 100) s_last_light = 50;
    s_warm_pct = (int)(warmth < 0 ? 0 : (warmth > 100 ? 100 : warmth));
    if (light_apply(s_light_pct, s_warm_pct))
        ESP_LOGI(TAG, "frontlight restored brightness=%d warmth=%d", s_light_pct, s_warm_pct);
}

void mos_shell_shade_show_now(mos_shell_shade_t kind) {
    if (kind == MOS_SHELL_SHADE_NONE) {
        mos_shell_shade_hide_now();
        return;
    }
    if (kind != MOS_SHELL_SHADE_NOTIFICATIONS && kind != MOS_SHELL_SHADE_CONTROLS) {
        kind = MOS_SHELL_SHADE_NOTIFICATIONS;
    }
    if (mos_shell_overlay_captures_input()) {
        ESP_LOGW(TAG, "shade %d refused: a call owns the screen", (int)kind);
        return;
    }
    if (s_kind == MOS_SHELL_SHADE_NONE && (mos_ui_dialog_active() || mos_wifi_visible() ||
                                              mos_bluetooth_visible())) {
        ESP_LOGI(TAG, "shade %d deferred: a dialog is open", (int)kind);
        return;
    }

    const bool was_open = (s_kind != MOS_SHELL_SHADE_NONE);
    layer_prepare();
    s_kind = kind;
    shade_rebuild();
    if (!was_open) mos_display_request_transition();
    mos_display_request_refresh(MOS_HAL_REFRESH_PARTIAL);
    ESP_LOGI(TAG, "shade %s (%s), %dx%d", kind == MOS_SHELL_SHADE_CONTROLS ? "control centre" : "notifications",
             was_open ? "rebuilt" : "open", (int)panel_w(), (int)s_sheet_h);
}

void mos_shell_shade_hide_now(void) {
    if (s_kind == MOS_SHELL_SHADE_NONE) return;
    s_kind = MOS_SHELL_SHADE_NONE;
    s_gesture = G_IDLE;
    np_stop_timer();
    if (s_value_timer) {
        lv_timer_delete(s_value_timer);
        s_value_timer = NULL;
    }
    if (s_root) {
        lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
        sheet_clear();
    } else {
        sheet_clear();
    }
    mos_display_request_transition();
    mos_display_request_refresh(MOS_HAL_REFRESH_PARTIAL);
    ESP_LOGI(TAG, "shade closed");
}

void mos_shell_shade_overlay_active_changed(bool active) {
    if (active == s_overlay_active) return;
    s_overlay_active = active;
    if (active) {
        shade_stop_timers();
        return;
    }
    if (s_kind == MOS_SHELL_SHADE_CONTROLS && s_root &&
        !lv_obj_has_flag(s_root, LV_OBJ_FLAG_HIDDEN)) {
        shade_rebuild();
        mos_display_request_refresh(MOS_HAL_REFRESH_PARTIAL);
    }
}

mos_shell_shade_t mos_shell_shade_kind(void) { return s_kind; }
bool mos_shell_shade_visible(void) { return s_kind != MOS_SHELL_SHADE_NONE; }

lv_group_t* mos_shell_shade_key_group(void) {
    /* No group: see shade_rebuild(). Kept for the keypad restore contract. */
    return NULL;
}

/* ---------------------------------------------------------------- input -- */

bool mos_shell_shade_handle_key(mos_hal_key_id_t id) {
    if (s_kind == MOS_SHELL_SHADE_NONE) return false;

    switch (id) {
        case MOS_HAL_KEY_BACK:
            mos_shell_shade_hide_now();
            return true;
        case MOS_HAL_KEY_HOME:
            /* home_now() hides the shade as part of returning home */
            mos_shell_home();
            return true;
        default:
            /* Nothing may leak to the app while a system sheet is open. */
            return true;
    }
}

bool mos_shell_shade_touch(const mos_hal_touch_t* ev, int32_t width, int32_t height) {
    (void)height;
    if (!ev || width <= 0) return false;
    if (mos_shell_overlay_captures_input()) {
        s_gesture = G_IDLE;
        return false;
    }
    /* A shell dialog is modal too; do not pull a shade over it. */
    if (s_kind == MOS_SHELL_SHADE_NONE && (mos_ui_dialog_active() || mos_wifi_visible() ||
                                              mos_bluetooth_visible())) {
        s_gesture = G_IDLE;
        return false;
    }

    const bool open = (s_kind != MOS_SHELL_SHADE_NONE);
    const mos_shell_shade_t side =
        ev->x < width / 2 ? MOS_SHELL_SHADE_NOTIFICATIONS : MOS_SHELL_SHADE_CONTROLS;

    switch (ev->phase) {
        case MOS_HAL_TOUCH_DOWN:
            s_x0 = ev->x;
            s_y0 = ev->y;
            s_side = side;
            if (open) {
                if (ev->y < s_sheet_h) {
                    s_gesture = G_SHEET;
                    return false; /* forwarded so sheet buttons work */
                }
                s_gesture = G_OUTSIDE;
                return true;
            }
            if (ev->y < (int32_t)MOS_SB_H) {
                s_gesture = G_STATUS_TAP;
                return true;
            }
            /* Top edge only, like a phone: a drag lower down is a scroll
             * (2026-12-20: Home and Add app pulled the shade). */
            if (ev->y < SH_TOP_ZONE) {
                s_gesture = G_TOP_DRAG;
                return false; /* forwarded until it proves to be a drag */
            }
            s_gesture = G_IDLE;
            return false;

        case MOS_HAL_TOUCH_MOVE: {
            const int32_t dx = ev->x - s_x0;
            const int32_t dy = ev->y - s_y0;
            switch (s_gesture) {
                case G_STATUS_TAP:
                    if (dy > SH_DRAG_MIN && iabs32(dx) * 2 < dy)
                        s_gesture = G_OPEN_WAIT;
                    return true;
                case G_TOP_DRAG:
                    if (dy > SH_DRAG_MIN && iabs32(dx) * 2 < dy) {
                        s_gesture = G_OPEN_WAIT;
                        /* LVGL already saw the DOWN: drop the press so the app
                         * does not get a click when the finger lifts. */
                        mos_input_cancel_gesture();
                        return true;
                    }
                    return false;
                case G_OPEN_WAIT:
                    return true;
                case G_SHEET:
                    if (s_y0 - ev->y > SH_DRAG_MIN) {
                        s_gesture = G_CLOSE_WAIT;
                        mos_input_cancel_gesture(); /* do not click the button */
                        return true;
                    }
                    return false;
                case G_OUTSIDE:
                case G_CLOSE_WAIT:
                    return true;
                default:
                    return false;
            }
        }

        case MOS_HAL_TOUCH_UP: {
            const gesture_t g = s_gesture;
            s_gesture = G_IDLE;
            switch (g) {
                case G_STATUS_TAP:
                    mos_shell_shade_show_now(s_side);
                    return true;
                case G_OPEN_WAIT:
                    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
                    return true;
                case G_OUTSIDE:
                case G_CLOSE_WAIT:
                    mos_shell_shade_hide_now();
                    return true;
                default:
                    return false; /* normal tap / forwarded release */
            }
        }

        default:
            return false;
    }
}

/* ----------------------------------------------------------------- init -- */

static void layer_delete_cb(lv_event_t* e) {
    if (lv_event_get_target(e) != s_root) return;
    shade_stop_timers();
    s_root = NULL;
    s_sheet = NULL;
    s_sheet_h = 0;
    s_kind = MOS_SHELL_SHADE_NONE;
    s_np_card = NULL;
    s_np_source = NULL;
    s_np_state = NULL;
    s_np_title = NULL;
    s_np_time = NULL;
    s_np_detail = NULL;
    s_np_play_btn = NULL;
    s_np_stop_btn = NULL;
    s_np_back_btn = NULL;
    s_np_fwd_btn = NULL;
    s_np_prev_btn = NULL;
    s_np_next_btn = NULL;
    s_np_queue_note = NULL;
    s_np_queue_supported = false;
}
