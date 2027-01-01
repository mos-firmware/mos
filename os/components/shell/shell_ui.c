/*
 * Mos shell — system chrome: status bar, toast, dialogs.
 *
 * Layout follows docs/DESIGN.md: 44 px bar, clock on the left at
 * x 40, Wi-Fi and battery inset 40 px from the right edge. Everything is black
 * on white; there are no grays because the panel is driven in 1-bit mode.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"

#include "mos_services.h"
#include "shell_internal.h"

static const char* TAG = "mos_shell";

static lv_obj_t* s_sb;
static lv_obj_t* s_clock;
static lv_obj_t* s_wifi;
static lv_obj_t* s_batt;
static lv_obj_t* s_status;
static lv_timer_t* s_chrome_timer;

static lv_obj_t* s_toast;
static lv_timer_t* s_toast_timer;
static bool s_toast_held;

static lv_obj_t* s_dialog;
static mos_event_cb s_dialog_cb;
static void* s_dialog_ctx;

lv_obj_t* mos_ui_screen(void) { return lv_screen_active(); }

/* ------------------------------------------------------------- helpers --- */

static int32_t panel_w(void) {
    int32_t w = 684, h = 0;
    mos_hal_display_size(&w, &h);
    return w;
}

static void format_clock(char* out, size_t cap) {
    int64_t now = mos_svc_time();
    if (now <= 0) {
        snprintf(out, cap, "--:--");
        return;
    }
    time_t t = (time_t)now;
    struct tm tm_local;
    if (!localtime_r(&t, &tm_local)) {
        snprintf(out, cap, "--:--");
        return;
    }
    if (mos_svc_settings_get_int("ui.clock24", 1) != 0) {
        snprintf(out, cap, "%02d:%02d", tm_local.tm_hour, tm_local.tm_min);
    } else {
        int h12 = tm_local.tm_hour % 12;
        if (h12 == 0) h12 = 12;
        snprintf(out, cap, "%d:%02d", h12, tm_local.tm_min);
    }
}

static const char* battery_glyph(int pct, bool charging) {
    if (charging) return "\xef\x8d\xb6"; /* U+F376 bolt */
    if (pct < 0) return "\xef\x8d\xb7";  /* U+F377 battery-slash */
    if (pct <= 10) return "\xef\x89\x84"; /* U+F244 empty */
    if (pct <= 35) return "\xef\x89\x83"; /* U+F243 quarter */
    if (pct <= 60) return "\xef\x89\x82"; /* U+F242 half */
    if (pct <= 85) return "\xef\x89\x81"; /* U+F241 three quarters */
    return "\xef\x89\x80";                /* U+F240 full */
}

/* --------------------------------------------------------------- chrome -- */

void mos_ui_refresh_chrome(void) {
    if (!s_sb) return;
    if (s_wifi && lv_obj_has_flag(s_wifi, LV_OBJ_FLAG_HIDDEN) == mos_wifi_connected()) {
        if (lv_obj_has_flag(s_wifi, LV_OBJ_FLAG_HIDDEN)) lv_obj_clear_flag(s_wifi, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_wifi, LV_OBJ_FLAG_HIDDEN);
    }

    char clock_text[16];
    format_clock(clock_text, sizeof(clock_text));
    if (s_clock && strcmp(lv_label_get_text(s_clock), clock_text) != 0)
        lv_label_set_text(s_clock, clock_text);

    if (s_batt) {
        int pct = mos_hal_battery_percent();
        const char* glyph = battery_glyph(pct, mos_hal_charging());
        if (strcmp(lv_label_get_text(s_batt), glyph) != 0) lv_label_set_text(s_batt, glyph);
    }
    mos_home_update_clock();
}

static void chrome_timer_cb(lv_timer_t* t) {
    (void)t;
    mos_ui_refresh_chrome();
}

void mos_ui_build_chrome(lv_obj_t* screen) {
    const int32_t w = panel_w();

    s_sb = mos_obj(screen);
    lv_obj_set_pos(s_sb, 0, 0);
    lv_obj_set_size(s_sb, w, MOS_SB_H);
    lv_obj_set_style_bg_color(s_sb, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_sb, LV_OPA_COVER, 0);

    /* Quiet status line (DESIGN): time left, network/battery right, hairline
     * under. Not the iOS composition — ours is one text run and two glyphs. */
    s_clock = mos_label(s_sb, "--:--", mos_font_body());
    lv_obj_align(s_clock, LV_ALIGN_LEFT_MID, MOS_MARGIN, 0);

    const lv_font_t* icons = mos_font_icon();
    s_batt = mos_label(s_sb, "\xef\x89\x80", icons);
    lv_obj_align(s_batt, LV_ALIGN_RIGHT_MID, -MOS_MARGIN + 6, 0);

    s_wifi = mos_label(s_sb, "\xef\x87\xab", icons); /* U+F1EB wifi */
    lv_obj_align(s_wifi, LV_ALIGN_RIGHT_MID, -MOS_MARGIN - 36, 0);

    s_status = mos_label(s_sb, "", mos_font_body());
    lv_obj_align(s_status, LV_ALIGN_LEFT_MID, MOS_MARGIN, 0);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(s_status, w - 2 * MOS_MARGIN - 120);
    lv_obj_add_flag(s_status, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* rule = mos_obj(s_sb);
    lv_obj_set_pos(rule, 0, MOS_SB_H - 1);
    lv_obj_set_size(rule, w, 1);
    lv_obj_set_style_bg_color(rule, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);

    if (!s_chrome_timer) {
        /* Clock granularity is minutes; e-ink must not wake every second. */
        s_chrome_timer = lv_timer_create(chrome_timer_cb, 15000, NULL);
        lv_timer_set_repeat_count(s_chrome_timer, -1);
    }
    mos_ui_refresh_chrome();
}

void mos_ui_set_status(const char* text) {
    if (!s_status || !s_clock) return;
    if (text && text[0]) {
        lv_label_set_text(s_status, text);
        lv_obj_clear_flag(s_status, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_clock, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_status, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_clock, LV_OBJ_FLAG_HIDDEN);
        mos_ui_refresh_chrome();
    }
}

/* ---------------------------------------------------------------- toast -- */

static void toast_delete_cb(lv_timer_t* t) {
    (void)t;
    s_toast_held = false;
    if (s_toast) {
        lv_obj_delete(s_toast);
        s_toast = NULL;
    }
    if (s_toast_timer) lv_timer_delete(s_toast_timer);
    s_toast_timer = NULL;
}

static void toast_show(const char* text, bool held) {
    if (!text || !text[0]) return;
    lv_obj_t* top = lv_layer_top();

    if (s_toast) {
        lv_obj_delete(s_toast);
        s_toast = NULL;
    }
    if (s_toast_timer) {
        lv_timer_delete(s_toast_timer);
        s_toast_timer = NULL;
    }

    s_toast = mos_label(top, text, mos_font_body());
    lv_obj_set_style_text_color(s_toast, lv_color_white(), 0);
    lv_obj_set_style_bg_color(s_toast, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_toast, MOS_TILE_R, 0);
    lv_obj_set_style_pad_hor(s_toast, 18, 0);
    lv_obj_set_style_pad_ver(s_toast, 12, 0);
    lv_label_set_long_mode(s_toast, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_max_width(s_toast, panel_w() - 2 * MOS_MARGIN - 24, 0);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -MOS_PINNED_ICON - 40);

    s_toast_timer = NULL;
    s_toast_held = held;
    if (!held) {
        s_toast_timer = lv_timer_create(toast_delete_cb, 2600, NULL);
        lv_timer_set_repeat_count(s_toast_timer, 1);
    }
}

void mos_ui_toast(const char* text) {
    if (!s_toast_held) toast_show(text, false);
}

void mos_ui_toast_hold(const char* text) { toast_show(text, true); }

void mos_ui_toast_release(void) {
    if (s_toast_held) toast_delete_cb(NULL);
}

void mos_ui_toastf(const char* fmt, ...) {
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    mos_ui_toast(buf);
}

/* --------------------------------------------------------------- dialog -- */

void mos_ui_dialog_dismiss(void) {
    if (s_dialog) {
        lv_obj_delete(s_dialog);
        s_dialog = NULL;
    }
    s_dialog_cb = NULL;
    s_dialog_ctx = NULL;
}

bool mos_ui_dialog_active(void) { return s_dialog != NULL; }

void mos_ui_dialog_answer(int answer) {
    mos_event_cb cb = s_dialog_cb;
    void* ctx = s_dialog_ctx;
    mos_ui_dialog_dismiss();
    if (cb) {
        int* value = lv_malloc(sizeof(int));
        if (value) {
            *value = answer;
            cb(NULL, MOS_EVENT_SUBMIT, value, ctx);
            lv_free(value);
        }
    }
}

static void dialog_button_cb(lv_event_t* e) {
    mos_ui_dialog_answer((int)(intptr_t)lv_event_get_user_data(e));
}

static lv_obj_t* dialog_button(lv_obj_t* parent, const char* text, int answer, bool filled, int32_t x,
                               int32_t y, int32_t w) {
    lv_obj_t* b = mos_obj(parent);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, 60);
    mos_card_style(b, MOS_TILE_R, 1);
    if (filled) {
        lv_obj_set_style_bg_color(b, lv_color_black(), 0);
    }
    lv_obj_t* l = mos_label(b, text, mos_font_body());
    if (filled) lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);

    lv_obj_add_event_cb(b, dialog_button_cb, LV_EVENT_CLICKED, (void*)(intptr_t)answer);
    return b;
}

void mos_ui_dialog(const char* title, const char* body, bool confirm, mos_event_cb cb, void* ctx) {
    if (s_dialog) mos_ui_dialog_dismiss();

    const int32_t w = panel_w();
    const int32_t dw = w - 2 * 60;
    const int32_t dh = 300;

    s_dialog = mos_obj(lv_layer_top());
    lv_obj_set_size(s_dialog, dw, dh);
    lv_obj_center(s_dialog);
    mos_card_style(s_dialog, MOS_CARD_R, 1);

    lv_obj_t* t = mos_label(s_dialog, title ? title : "", mos_font_title());
    lv_obj_set_pos(t, 28, 24);
    lv_obj_set_width(t, dw - 56);
    lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_WRAP);

    lv_obj_t* b = mos_label(s_dialog, body ? body : "", mos_font_body());
    lv_obj_set_pos(b, 28, 74);
    lv_obj_set_width(b, dw - 56);
    lv_label_set_long_mode(b, LV_LABEL_LONG_MODE_WRAP);

    s_dialog_cb = cb;
    s_dialog_ctx = ctx;

    if (confirm) {
        const int32_t bw = (dw - 56 - 20) / 2;
        dialog_button(s_dialog, "Cancel", 0, false, 28, dh - 60 - 28, bw);
        dialog_button(s_dialog, "OK", 1, true, 28 + bw + 20, dh - 60 - 28, bw);
    } else {
        dialog_button(s_dialog, "OK", 1, true, dw - 28 - 160, dh - 60 - 28, 160);
    }
    ESP_LOGD(TAG, "dialog: %s", title ? title : "");
}
