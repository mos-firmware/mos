/*
 * Mos shell — settings page (shell-owned, not an app).
 *
 * iOS-style grouped list in black and white: 36 px icon tiles, 76 px rows,
 * 24 px group radius, 2 px outlines, separators inset past the icon column.
 * The page is rebuilt on demand so values (language, battery, app list) are
 * always fresh; the toggle is persisted through mos_svc_settings_*.
 */
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "mos_runtime.h"
#include "mos_services.h"
#include "mos_firmware.h"
#include "shell_internal.h"
#include "shell_firmware_items.h"
#include "mos_placement.h"

static const char* TAG = "mos_shell";

#define ROW_H 76
#define GROUP_INSET 32
#define SWITCH_KEY "ui.clock24"

typedef enum {
    SETTINGS_LIST = 0,
    SETTINGS_DETAILS,
    SETTINGS_CONFIRM,
    SETTINGS_FIRMWARE,
    SETTINGS_FIRMWARE_SOURCES,
    SETTINGS_FIRMWARE_CONFIRM,
    SETTINGS_FIRMWARE_ROLE, /* reader+writer layout: one role's detail */
} settings_view_t;

static lv_obj_t* s_settings;
static bool s_visible;
static settings_view_t s_view = SETTINGS_LIST;
static mos_app_info_t s_detail;
static char s_detail_status[160];
static lv_obj_t* s_fw_stage_label;
static lv_obj_t* s_fw_progress_bar;
static lv_obj_t* s_fw_percent_label;

static void rebuild(void);
static void rebuild_firmware(void);
static void open_app_details(const char* id);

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

/* glyphs (see assets/mos_icon_30.c) */
#define G_WIFI   "\xef\x87\xab" /* U+F1EB */
#define G_BT     "\xef\x8a\x93" /* U+F293 */
#define G_BOOK   "\xee\x81\x8b" /* U+E04B */
#define G_SUN    "\xef\x86\x85" /* U+F185 */
#define G_APP    "\xef\x81\xb5" /* U+F075 */
#define G_GLOBE  "\xef\x82\xac" /* U+F0AC */
#define G_BATT   "\xef\x89\x82" /* U+F242 */
#define G_CLOCK  "\xef\x80\x97" /* U+F017 */
#define G_CHEV   "\xef\x84\x85" /* U+F105 */
#define G_GEAR   "\xef\x80\x93" /* U+F013 */
#define G_HOME   "\xef\x80\x95" /* U+F015 house */
#define G_DL     "\xef\x80\x99" /* U+F019 download (transfer) */

/* ------------------------------------------------------------- building --- */

/* Widths are computed from the constants, not read back from LVGL: a freshly
 * created object has no laid-out size yet (lv_obj_get_width() returns 0 until
 * the first layout pass, which is why row contents used to vanish). */
static int32_t group_width(void) { return panel_w() - 2 * GROUP_INSET; }

static lv_obj_t* group_card(lv_obj_t* parent, int32_t y, int rows) {
    lv_obj_t* g = mos_obj(parent);
    lv_obj_set_pos(g, GROUP_INSET, y);
    lv_obj_set_size(g, group_width(), rows * ROW_H);
    mos_card_style(g, MOS_CARD_R, 1);
    return g;
}

static void separator(lv_obj_t* group, int32_t y) {
    lv_obj_t* line = mos_obj(group);
    lv_obj_set_pos(line, 68, y);
    lv_obj_set_size(line, group_width() - 2 - 68 - 16, 1);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
}

static lv_obj_t* row_base(lv_obj_t* group, int idx, const char* glyph, const char* label, bool chevron,
                          lv_event_cb_t cb, void* user, const char* value) {
    lv_obj_t* row = mos_obj(group);
    lv_obj_set_pos(row, 0, idx * ROW_H);
    lv_obj_set_size(row, group_width() - 2, ROW_H);

    lv_obj_t* tile = mos_obj(row);
    lv_obj_set_pos(tile, 16, (ROW_H - 36) / 2);
    lv_obj_set_size(tile, 36, 36);
    mos_tile_style(tile, MOS_TILE_R, 1);
    lv_obj_t* gi = mos_label(tile, glyph ? glyph : G_APP, mos_font_icon());
    lv_obj_center(gi);

    lv_obj_t* text = mos_label(row, label, mos_font_body());
    lv_obj_set_pos(text, 68, (ROW_H - 34) / 2);

    if (value && value[0]) {
        lv_obj_t* v = mos_label(row, value, mos_font_caption());
        lv_obj_align(v, LV_ALIGN_RIGHT_MID, chevron ? -40 : -20, 0);
    }
    if (chevron) {
        /* U+F105 lives in the icon font, not in Montserrat. */
        lv_obj_t* c = mos_label(row, G_CHEV, mos_font_icon());
        lv_obj_align(c, LV_ALIGN_RIGHT_MID, -18, 0);
    }
    if (cb) {
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user);
    }
    return row;
}

/* --------------------------------------------------------------- toggle --- */

typedef struct {
    lv_obj_t* track;
    lv_obj_t* knob;
    bool on;
} toggle_t;

static toggle_t s_toggle;

static void toggle_paint(toggle_t* t) {
    if (!t->track || !t->knob) return;
    lv_obj_set_style_bg_color(t->track, t->on ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_bg_color(t->knob, t->on ? lv_color_white() : lv_color_black(), 0);
    lv_obj_set_pos(t->knob, t->on ? 72 - 4 - 28 : 4, 4);
}

static void toggle_cb(lv_event_t* e) {
    toggle_t* t = lv_event_get_user_data(e);
    if (!t) return;
    t->on = !t->on;
    toggle_paint(t);
    mos_svc_settings_set_int(SWITCH_KEY, t->on ? 1 : 0);
    mos_ui_refresh_chrome();
    mos_display_request_full();
}

static lv_obj_t* toggle_row(lv_obj_t* group, int idx, const char* glyph, const char* label, bool on) {
    lv_obj_t* row = row_base(group, idx, glyph, label, false, NULL, NULL, NULL);

    lv_obj_t* track = mos_obj(row);
    lv_obj_set_size(track, 72, 36);
    lv_obj_align(track, LV_ALIGN_RIGHT_MID, -20, 0);
    lv_obj_set_style_radius(track, 4, 0); /* square-ish, not a pill */
    lv_obj_set_style_border_width(track, 1, 0);
    lv_obj_set_style_border_color(track, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_add_flag(track, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* knob = mos_obj(track);
    lv_obj_set_size(knob, 28, 28);
    lv_obj_set_style_radius(knob, 2, 0);
    lv_obj_set_style_bg_opa(knob, LV_OPA_COVER, 0);

    s_toggle.track = track;
    s_toggle.knob = knob;
    s_toggle.on = on;
    toggle_paint(&s_toggle);
    lv_obj_add_event_cb(track, toggle_cb, LV_EVENT_CLICKED, &s_toggle);
    return row;
}

/* ---------------------------------------------------------------- apps --- */

/* Selecting an installed app in Settings shows its details; launching stays on
 * the Home tiles. */
static void app_row_cb(lv_event_t* e) {
    const char* id = lv_event_get_user_data(e);
    if (id && id[0]) open_app_details(id);
}

#ifndef MOS_MINIMAL
static void wifi_cb(lv_event_t* e) {
    (void)e;
    mos_wifi_open();
}

static void bluetooth_cb(lv_event_t* e) {
    (void)e;
    mos_bluetooth_open();
}
#endif

static void reader_cb(lv_event_t* e) {
    (void)e;
    mos_shell_open_app("reader");
}

static void display_cb(lv_event_t* e) {
    (void)e;
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
}

static void transfer_cb(lv_event_t* e) {
    (void)e;
    mos_transfer_open();
}

static void done_cb(lv_event_t* e) {
    (void)e;
    mos_shell_home();
}

/* Testability without a SIM: walks the real overlay/policy path. Pressing it
 * again (or the overlay buttons) answers and hangs up. Also available to the
 * cellular service as mos_shell_system_event(MOS_SHELL_EVENT_TEST, ...). */
static void test_call_cb(lv_event_t* e) {
    (void)e;
    mos_shell_system_event(MOS_SHELL_EVENT_TEST, "Test Caller|+1 555 0100");
}

/* -------------------------------------------------------- app details --- */

static bool find_app_info(const char* id, mos_app_info_t* out) {
    if (!id || !out) return false;
    int n = mos_app_count();
    if (n < 0) n = 0;
    for (int i = 0; i < n; ++i) {
        mos_app_info_t info;
        if (mos_app_info(i, &info) && strcmp(info.id, id) == 0) {
            *out = info;
            return true;
        }
    }
    return false;
}

static void scroll_top(void) {
    if (s_settings) lv_obj_scroll_to_y(s_settings, 0, LV_ANIM_OFF);
}

static lv_obj_t* nav_button(lv_obj_t* parent, int32_t x, const char* text, lv_event_cb_t cb) {
    lv_obj_t* b = mos_obj(parent);
    lv_obj_set_pos(b, x, 16);
    lv_obj_set_size(b, 96, 46);
    mos_card_style(b, MOS_TILE_R, 1);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_center(mos_label(b, text, mos_font_body()));
    return b;
}

static lv_obj_t* action_button(lv_obj_t* parent, const char* text, int32_t x, int32_t y,
                               int32_t w, bool filled, lv_event_cb_t cb) {
    lv_obj_t* b = mos_obj(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, 64);
    mos_card_style(b, MOS_TILE_R, 1);
    if (filled) lv_obj_set_style_bg_color(b, lv_color_black(), 0);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* l = mos_label(b, text, mos_font_body());
    if (filled) lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);
    return b;
}

static void rebuild_async(void* user_data) {
    (void)user_data;
    if (!s_visible || !s_settings) return;
    rebuild();
    scroll_top();
    mos_display_request_full();
}

/* A row or button inside s_settings may be the object dispatching the current
 * event. Rebuild after that event returns instead of deleting it underneath
 * LVGL; the UI task next runs this on its timer handler. */
static void request_rebuild(void) {
    (void)lv_async_call(rebuild_async, NULL);
}

static void open_app_details(const char* id) {
    mos_app_info_t info;
    if (!find_app_info(id, &info)) return;
    s_detail = info;
    s_detail_status[0] = '\0';
    s_view = SETTINGS_DETAILS;
    request_rebuild();
}

static settings_view_t fw_back_view(void); /* where Back goes from a firmware sub-view */

static void detail_back_cb(lv_event_t* e) {
    (void)e;
    if (s_view == SETTINGS_FIRMWARE_CONFIRM || s_view == SETTINGS_FIRMWARE_SOURCES ||
        s_view == SETTINGS_FIRMWARE_ROLE)
        s_view = fw_back_view();
    else s_view = s_view == SETTINGS_CONFIRM ? SETTINGS_DETAILS : SETTINGS_LIST;
    s_detail_status[0] = '\0';
    request_rebuild();
}

static void remove_action_cb(lv_event_t* e) {
    (void)e;
    s_detail_status[0] = '\0';
    s_view = SETTINGS_CONFIRM;
    request_rebuild();
}

static void cancel_remove_cb(lv_event_t* e) {
    (void)e;
    s_detail_status[0] = '\0';
    s_view = SETTINGS_DETAILS;
    request_rebuild();
}

static void confirm_remove_cb(lv_event_t* e) {
    (void)e;
    char id[48];
    char name[64];
    snprintf(id, sizeof(id), "%s", s_detail.id);
    snprintf(name, sizeof(name), "%s", s_detail.name);

    /* Keep-data is the default: app files go, the data directory stays. */
    const int rc = mos_app_remove(id, true);
    if (rc != MOS_OK) {
        mos_app_info_t latest;
        if (find_app_info(id, &latest)) s_detail = latest;
        snprintf(s_detail_status, sizeof(s_detail_status),
                 "Could not remove %s completely (error %d).", name, rc);
        s_view = SETTINGS_DETAILS;
        request_rebuild();
        return;
    }

    s_view = SETTINGS_LIST;
    s_detail_status[0] = '\0';
    request_rebuild();
    mos_ui_toastf("Removed %s. Data kept.", name);
}

static void detail_header(lv_obj_t* parent, const char* title, lv_event_cb_t back_cb) {
    const int32_t w = panel_w();
    lv_obj_t* t = mos_label(parent, title, mos_font_title());
    lv_obj_set_pos(t, MOS_MARGIN, 12);
    lv_obj_set_width(t, w - 2 * MOS_MARGIN - 2 * 96 - 8 - 16);
    lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);
    nav_button(parent, w - MOS_MARGIN - 2 * 96 - 8, "Back", back_cb);
    nav_button(parent, w - MOS_MARGIN - 96, "Done", done_cb);
}

static void app_pin_cb(lv_event_t* e) {
    (void)e;
    const bool pinned = mos_home_dock_pinned(s_detail.id);
    if (!mos_home_dock_set(s_detail.id, !pinned))
        snprintf(s_detail_status, sizeof(s_detail_status), "The dock holds four items. Unpin one first.");
    else s_detail_status[0] = '\0';
    request_rebuild();
}

static void rebuild_details(void) {
    detail_header(s_settings, s_detail.name[0] ? s_detail.name : s_detail.id, detail_back_cb);

    int32_t y = 76;
    if (s_detail_status[0]) {
        lv_obj_t* st = mos_label(s_settings, s_detail_status, mos_font_caption());
        lv_obj_set_pos(st, MOS_MARGIN, y);
        lv_obj_set_width(st, group_width());
        lv_label_set_long_mode(st, LV_LABEL_LONG_MODE_WRAP);
        y += 96;
    }

    char version[24];
    char size[24];
    snprintf(version, sizeof(version), "%s", s_detail.version[0] ? s_detail.version : "Unknown");
    if (s_detail.size >= 1024) {
        snprintf(size, sizeof(size), "%u KB", (unsigned)(s_detail.size / 1024));
    } else {
        snprintf(size, sizeof(size), "%u B", (unsigned)s_detail.size);
    }

    lv_obj_t* info = group_card(s_settings, y, 4);
    row_base(info, 0, G_APP, "App ID", false, NULL, NULL, s_detail.id);
    separator(info, ROW_H);
    row_base(info, 1, G_GEAR, "Version", false, NULL, NULL, version);
    separator(info, 2 * ROW_H);
    row_base(info, 2, G_DL, "Size", false, NULL, NULL, size);
    separator(info, 3 * ROW_H);
    row_base(info, 3, G_APP, "Status", false, NULL, NULL, s_detail.running ? "Running" : "Installed");

    const int32_t after = y + 4 * ROW_H;
    lv_obj_t* note = mos_label(s_settings, "Removing the app keeps its data on the SD card.",
                               mos_font_caption());
    lv_obj_set_pos(note, MOS_MARGIN, after + 12);
    lv_obj_set_width(note, group_width());
    lv_label_set_long_mode(note, LV_LABEL_LONG_MODE_WRAP);
    action_button(s_settings, mos_home_dock_pinned(s_detail.id) ? "Unpin from dock" : "Pin to dock",
                  MOS_MARGIN, after + 52, group_width(), false, app_pin_cb);
    action_button(s_settings, "Remove app", MOS_MARGIN, after + 132, group_width(), true,
                  remove_action_cb);
}

static void rebuild_confirm(void) {
    detail_header(s_settings, s_detail.name[0] ? s_detail.name : s_detail.id, detail_back_cb);

    lv_obj_t* card = mos_obj(s_settings);
    lv_obj_set_pos(card, MOS_MARGIN, 76);
    lv_obj_set_size(card, group_width(), 340);
    mos_card_style(card, MOS_CARD_R, 1);

    lv_obj_t* title = mos_label(card, "Remove this app?", mos_font_title());
    lv_obj_set_pos(title, 24, 24);
    lv_obj_t* body = mos_label(card,
                               "The app files are deleted. Saved app data stays on the SD card. "
                               "You can install the app again later.",
                               mos_font_body());
    lv_obj_set_pos(body, 24, 82);
    lv_obj_set_width(body, group_width() - 48);
    lv_label_set_long_mode(body, LV_LABEL_LONG_MODE_WRAP);

    const int32_t bw = (group_width() - 48 - 20) / 2;
    action_button(card, "Cancel", 24, 340 - 60 - 24, bw, false, cancel_remove_cb);
    action_button(card, "Remove", 24 + bw + 20, 340 - 60 - 24, bw, true, confirm_remove_cb);
}

/* --------------------------------------------------------- home layout --- */

static mos_firmware_action_t s_fw_action;
static MOS_PSRAM_BSS char s_fw_sources[32][96];
static char s_fw_selected[96];
static bool s_fw_host;
static int s_fw_role; /* role the detail/confirm/sources views act on (0 reader, 1 writer) */

static mos_firmware_role_t fw_role(void) {
    return s_fw_role == 1 && mos_fwi_dual() ? MOS_FIRMWARE_ROLE_WRITER : MOS_FIRMWARE_ROLE_READER;
}
static settings_view_t fw_back_view(void) {
    if (!mos_fwi_dual() || s_view == SETTINGS_FIRMWARE_ROLE) return SETTINGS_FIRMWARE;
    /* mOS updates are not role-specific and start from the list. */
    const bool host = s_view == SETTINGS_FIRMWARE_SOURCES ? s_fw_host : s_fw_action == MOS_FIRMWARE_UPDATE_HOST;
    return host ? SETTINGS_FIRMWARE : SETTINGS_FIRMWARE_ROLE;
}

static void swupdate_cb(lv_event_t* e) {
    (void)e;
    mos_swupdate_open();
}
static void firmware_cb(lv_event_t* e) {
    (void)e;
    s_view = SETTINGS_FIRMWARE;
    request_rebuild();
}
static void firmware_role_cb(lv_event_t* e) {
    s_fw_role = (int)(intptr_t)lv_event_get_user_data(e);
    s_view = SETTINGS_FIRMWARE_ROLE;
    request_rebuild();
}
void mos_settings_open_firmware(void) {
    /* Home calls on the UI thread. Its tile remains alive while Settings is
     * rebuilt, so show the launch confirmation before the next panel flush. */
    mos_shell_show_settings();
    mos_firmware_status_t st;
    mos_firmware_status(&st);
    s_fw_action = MOS_FIRMWARE_LAUNCH;
    s_fw_role = 0;
    s_view = st.installed && !st.pending && !st.busy ? SETTINGS_FIRMWARE_CONFIRM : SETTINGS_FIRMWARE;
    rebuild();
    scroll_top();
    mos_display_request_full();
}
static void firmware_confirm_cb(lv_event_t* e) {
    s_fw_action = (mos_firmware_action_t)(intptr_t)lv_event_get_user_data(e);
    s_view = SETTINGS_FIRMWARE_CONFIRM;
    request_rebuild();
}
static void firmware_run_cb(lv_event_t* e) {
    (void)e;
    if (!mos_firmware_role_start(fw_role(), s_fw_action, s_fw_selected))
        mos_ui_toastf("Firmware operation unavailable. Try again when idle.");
    s_view = fw_back_view();
    request_rebuild();
}
static void firmware_pick_cb(lv_event_t* e) {
    const char* name = lv_event_get_user_data(e);
    snprintf(s_fw_selected, sizeof(s_fw_selected), "%s", name);
    s_fw_action = s_fw_host ? MOS_FIRMWARE_UPDATE_HOST : MOS_FIRMWARE_INSTALL;
    s_view = SETTINGS_FIRMWARE_CONFIRM;
    request_rebuild();
}
static void firmware_sources_cb(lv_event_t* e) {
    s_fw_host = lv_event_get_user_data(e) != NULL;
    s_view = SETTINGS_FIRMWARE_SOURCES;
    request_rebuild();
}
static lv_obj_t* firmware_note(const char* text, int y) {
    lv_obj_t* l = mos_label(s_settings, text, mos_font_body());
    lv_obj_set_pos(l, MOS_MARGIN, y);
    lv_obj_set_width(l, group_width());
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    return l;
}
static void firmware_progress_update(const mos_firmware_status_t* st) {
    const char* stage = st->stage[0] ? st->stage : "Preparing firmware operation";
    if (strcmp(lv_label_get_text(s_fw_stage_label), stage)) lv_label_set_text(s_fw_stage_label, stage);
    if (lv_bar_get_value(s_fw_progress_bar) != st->percent)
        lv_bar_set_value(s_fw_progress_bar, st->percent, LV_ANIM_OFF);
    char text[16];
    snprintf(text, sizeof(text), "%u%%", st->percent);
    if (strcmp(lv_label_get_text(s_fw_percent_label), text)) lv_label_set_text(s_fw_percent_label, text);
}
static void firmware_action(const char* text, int y, lv_event_cb_t cb, intptr_t value) {
    lv_obj_t* g = group_card(s_settings, y, 1);
    row_base(g, 0, G_DL, text, true, cb, (void*)value, NULL);
}
/* Reader+writer layout, top page: one section per role, then the mOS update. */
static void rebuild_firmware_roles(void) {
    int y = 84;
    for (int role = 0; role < 2; ++role) {
        mos_firmware_status_t r;
        mos_fwi_status(role, &r);
        lv_obj_t* cap = mos_label(s_settings, role ? "WRITER" : "READER", mos_font_caption());
        lv_obj_set_pos(cap, MOS_MARGIN, y);
        lv_obj_t* g = group_card(s_settings, y + 34, 1);
        row_base(g, 0, G_BOOK, r.installed || r.pending ? (r.name[0] ? r.name : "Firmware") : "No firmware installed",
                 true, firmware_role_cb, (void*)(intptr_t)role,
                 r.pending ? "Reinstall" : r.installed ? r.version : "");
        y += 34 + ROW_H + 24;
    }
    mos_firmware_status_t st;
    mos_fwi_status(0, &st);
    if (st.message[0]) {
        firmware_note(st.message, y);
        y += 100;
    }
    if (st.enabled) firmware_action("Update mOS from SD", y, firmware_sources_cb, 1);
}
static void rebuild_firmware(void) {
    mos_firmware_status_t st;
    mos_fwi_status(s_fw_role, &st);
    if (mos_fwi_dual()) {
        const char* title = s_view == SETTINGS_FIRMWARE ? "Firmwares" :
            s_fw_role == 1 ? "Writer firmware" : "Reader firmware";
        if (s_view == SETTINGS_FIRMWARE_CONFIRM && s_fw_action == MOS_FIRMWARE_UPDATE_HOST) title = "Firmwares";
        if (s_view == SETTINGS_FIRMWARE_SOURCES && s_fw_host) title = "Firmwares";
        detail_header(s_settings, title, detail_back_cb);
        if (s_view == SETTINGS_FIRMWARE && !st.busy) {
            rebuild_firmware_roles();
            return;
        }
    } else {
        detail_header(s_settings, "Firmwares", detail_back_cb);
    }
    if (s_view == SETTINGS_FIRMWARE_CONFIRM) {
        const char* text = "";
        switch (s_fw_action) {
        case MOS_FIRMWARE_INSTALL:
            text = "Install this firmware? It replaces the current firmware and has full device access. "
                   "Its updates must go through mOS. Saved data is kept."; break;
        case MOS_FIRMWARE_UPDATE_HOST:
            text = "Update mOS and restart? The saved firmware will be reinstalled after the new mOS starts. "
                   "Keep power connected and the SD card inserted."; break;
        case MOS_FIRMWARE_REMOVE:
            text = "Remove the installed firmware? Its saved SD image and all saved data will be kept."; break;
        case MOS_FIRMWARE_LAUNCH:
            text = "Start this firmware? The device will restart. Use its mOS entry to return. "
                   "Power-on will resume the firmware until you return to mOS."; break;
        case MOS_FIRMWARE_RESTORE:
            text = "Reinstall the verified saved image from SD? Saved data will be kept."; break;
        }
        firmware_note(text, 96);
        if (s_fw_action == MOS_FIRMWARE_INSTALL || s_fw_action == MOS_FIRMWARE_UPDATE_HOST)
            firmware_note(s_fw_selected, 360);
        action_button(s_settings, "Cancel", MOS_MARGIN, 470, 180, false, detail_back_cb);
        action_button(s_settings, "Continue", MOS_MARGIN + 204, 470, 210, true, firmware_run_cb);
        return;
    }
    if (s_view == SETTINGS_FIRMWARE_SOURCES) {
        firmware_note(s_fw_host ? "Choose an mOS update from /firmwares on the SD card." :
            mos_fwi_dual() ? (s_fw_role == 1 ? "Choose a writer firmware (MicroSlate, XType or Draftling) from /firmwares on the SD card." :
                                               "Choose a reader firmware (CrossPoint or CrossInk) from /firmwares on the SD card.") :
            "Choose a compatible firmware from /firmwares on the SD card.", 90);
        int n = mos_firmware_sources(s_fw_sources, 32);
        for (int i = 0; i < n; ++i) {
            lv_obj_t* g = group_card(s_settings, 210 + i * (ROW_H + 8), 1);
            row_base(g, 0, G_DL, s_fw_sources[i], true, firmware_pick_cb, s_fw_sources[i], NULL);
        }
        if (!n) firmware_note("No .bin images found. Eject USB and check the SD card.", 240);
        return;
    }
    char detail[300];
    snprintf(detail, sizeof(detail), "%s%s%s\n%s\n%lu bytes, slot 0x%lx\n%s", st.name[0] ? st.name : "No firmware installed",
        st.version[0] ? " / " : "", st.version, st.source, (unsigned long)st.size,
        (unsigned long)st.slot,
        st.installed ? "Installed. Saved data stays on SD." : st.pending ? "Reinstall pending." : "");
    firmware_note(st.busy ? "Firmware operation in progress" : detail, 90);
    firmware_note(st.message, 300);
    if (st.busy) {
        s_fw_stage_label = firmware_note("", 410);
        s_fw_progress_bar = lv_bar_create(s_settings);
        lv_obj_set_pos(s_fw_progress_bar, MOS_MARGIN, 470);
        lv_obj_set_size(s_fw_progress_bar, group_width(), 24);
        lv_obj_set_style_bg_color(s_fw_progress_bar, lv_color_white(), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(s_fw_progress_bar, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_color(s_fw_progress_bar, lv_color_black(), LV_PART_MAIN);
        lv_obj_set_style_border_width(s_fw_progress_bar, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(s_fw_progress_bar, 0, LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_fw_progress_bar, lv_color_black(), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(s_fw_progress_bar, LV_OPA_COVER, LV_PART_INDICATOR);
        lv_obj_set_style_radius(s_fw_progress_bar, 0, LV_PART_INDICATOR);
        lv_bar_set_range(s_fw_progress_bar, 0, 100);
        s_fw_percent_label = firmware_note("", 512);
        firmware_progress_update(&st);
        firmware_note("Please wait until installation finishes.", 580);
        return;
    }
    if (!st.enabled) return;
    int y = 480;
    if (st.installed && !st.pending) {
        firmware_action("Start firmware", y, firmware_confirm_cb, MOS_FIRMWARE_LAUNCH); y += ROW_H + 10;
    }
    if (st.size && !st.pending) {
        firmware_action("Remove (keep data)", y, firmware_confirm_cb, MOS_FIRMWARE_REMOVE); y += ROW_H + 10;
    }
    if (st.pending) {
        firmware_action("Retry reinstall", y, firmware_confirm_cb, MOS_FIRMWARE_RESTORE); y += ROW_H + 10;
    }
    firmware_action(mos_fwi_dual() ? (st.installed || st.pending ? "Replace from SD" : "Install from SD") : "Install from SD",
                    y, firmware_sources_cb, 0);
    y += ROW_H + 10;
    if (!mos_fwi_dual()) firmware_action("Update mOS from SD", y, firmware_sources_cb, 1);
}
static void firmware_poll(lv_timer_t* timer) {
    (void)timer;
    static mos_firmware_status_t previous;
    static uint32_t last_draw;
    mos_firmware_status_t st;
    mos_fwi_status(s_visible && s_view >= SETTINGS_FIRMWARE ? s_fw_role : 0, &st);
    mos_home_firmware_result(st.busy, st.message);
    if (!memcmp(&st, &previous, sizeof(st))) return;
    /* Coalesce fast worker steps; completion/errors are always immediate. */
    uint32_t now = lv_tick_get();
    if (st.busy && previous.busy && now - last_draw < 3000) return;
    if (st.busy && s_visible && (s_view == SETTINGS_FIRMWARE || s_view == SETTINGS_FIRMWARE_ROLE) &&
        s_fw_progress_bar) {
        if (st.percent == previous.percent && !strcmp(st.stage, previous.stage)) return;
        firmware_progress_update(&st);
        previous = st;
        last_draw = now;
        mos_display_request_refresh(MOS_HAL_REFRESH_FAST);
        return;
    }
    if (previous.busy && !st.busy) mos_home_refresh();
    previous = st;
    last_draw = now;
    if (s_visible && (s_view == SETTINGS_FIRMWARE || s_view == SETTINGS_FIRMWARE_ROLE)) request_rebuild();
}

static lv_obj_t* s_layout_value;

/* Cycles 0 -> 1 -> 2 -> 0. Persisted and applied immediately: the home screen
 * is rebuilt in place while it is hidden behind Settings, so returning with Done
 * shows the new layout without a reboot. */
static void layout_cycle_cb(lv_event_t* e) {
    (void)e;
    const int next = (mos_home_current_variant() + 1) % MOS_HOME_VARIANT_COUNT;
    mos_home_set_variant(next);
    if (s_layout_value) lv_label_set_text(s_layout_value, mos_home_variant_name(next));
    mos_display_request_full();
}

static void layout_row(lv_obj_t* group, int idx) {
    lv_obj_t* row = row_base(group, idx, G_HOME, "Home layout", false, layout_cycle_cb, NULL, NULL);
    s_layout_value = mos_label(row, mos_home_variant_name(mos_home_current_variant()), mos_font_caption());
    lv_obj_align(s_layout_value, LV_ALIGN_RIGHT_MID, -20, 0);
}

/* ------------------------------------------------------------- rebuild --- */

static void rebuild_list(void) {
    if (!s_settings) return;
    lv_obj_clean(s_settings);
    s_toggle.track = NULL;
    s_toggle.knob = NULL;

    const int32_t w = panel_w();

    lv_obj_t* title = mos_label(s_settings, "Settings", mos_font_title());
    lv_obj_set_pos(title, MOS_MARGIN, 12);

    s_layout_value = NULL;

    nav_button(s_settings, w - MOS_MARGIN - 96, "Done", done_cb);

    int32_t y = 76;
    mos_firmware_status_t firmware;
    mos_firmware_status(&firmware);
    if (mos_fwi_dual()) { /* reader+writer: a pending reinstall of either role shows here */
        mos_firmware_status_t writer;
        mos_fwi_status(1, &writer);
        firmware.pending = firmware.pending || writer.pending;
    }
    if (firmware.enabled || firmware.message[0]) {
        mos_update_status_t up;
        mos_update_status(&up);
        lv_obj_t* fw = group_card(s_settings, y, 2);
        row_base(fw, 0, G_DL, "Software update", true, swupdate_cb, NULL,
                 up.firmware_ready ? "Ready" : "");
        separator(fw, ROW_H);
        row_base(fw, 1, G_DL, "Firmwares", true, firmware_cb, NULL,
                 !firmware.enabled ? "Unavailable" : firmware.busy ? "Working" : firmware.pending ? "Reinstall" : "");
        y += 2 * ROW_H + 14;
    }

    /* connections */
#ifndef MOS_MINIMAL
    lv_obj_t* conn = group_card(s_settings, y, 2);
    row_base(conn, 0, G_WIFI, "Wi-Fi", true, wifi_cb, NULL, mos_wifi_state_text());
    separator(conn, ROW_H);
    row_base(conn, 1, G_BT, "Bluetooth", true, bluetooth_cb, NULL, mos_bluetooth_state_text());
    y += 2 * ROW_H + 14;
#endif

    /* reader / display */
    lv_obj_t* dev = group_card(s_settings, y, 3);
    char reader_value[64];
    if (!mos_svc_settings_get("reader.title", reader_value, sizeof(reader_value)) ||
        !reader_value[0]) {
        snprintf(reader_value, sizeof(reader_value), "No library");
    }
    row_base(dev, 0, G_BOOK, MOS_READER_NAME, true, reader_cb, NULL, reader_value);
    separator(dev, ROW_H);
    row_base(dev, 1, G_SUN, "Display", true, display_cb, NULL, "Frontlight");
    separator(dev, 2 * ROW_H);
    layout_row(dev, 2);
    y += 3 * ROW_H + 14;

    /* apps */
    mos_app_info_t info;
    int apps = mos_app_count();
    if (apps < 0) apps = 0;
    int shown = apps > 5 ? 5 : apps;
    int rows = shown > 0 ? shown : 1;
    lv_obj_t* apps_group = group_card(s_settings, y, rows);
    if (shown == 0) {
        row_base(apps_group, 0, G_GEAR, "No apps installed", false, NULL, NULL, NULL);
    }
    static char s_app_ids[5][48];
    for (int i = 0; i < shown; ++i) {
        if (!mos_app_info(i, &info)) continue;
        if (i > 0) separator(apps_group, i * ROW_H);
        snprintf(s_app_ids[i], sizeof(s_app_ids[i]), "%s", info.id);
        row_base(apps_group, i, mos_icon_glyph(info.id, info.name) ? mos_icon_glyph(info.id, info.name) : G_APP,
                 info.name, true, app_row_cb, s_app_ids[i], info.version);
    }
    y += rows * ROW_H + 14;

    /* transfer: the SD card to a computer, over Wi-Fi or the cable */
    char transfer[32];
    mos_transfer_status(transfer, sizeof(transfer));
    lv_obj_t* stor = group_card(s_settings, y, 1);
    row_base(stor, 0, G_DL, "Transfer", true, transfer_cb, NULL, transfer);
    y += ROW_H + 14;

    /* system */
    char battery[16];
    int pct = mos_hal_battery_percent();
    if (pct >= 0) {
        snprintf(battery, sizeof(battery), "%d%%", pct);
    } else {
        snprintf(battery, sizeof(battery), "--");
    }
    lv_obj_t* sys = group_card(s_settings, y, 4);
    row_base(sys, 0, G_GLOBE, "Language", false, NULL, NULL, mos_svc_language());
    separator(sys, ROW_H);
    row_base(sys, 1, G_BATT, "Battery", false, NULL, NULL, battery);
    separator(sys, 2 * ROW_H);
    toggle_row(sys, 2, G_CLOCK, "24-hour clock", mos_svc_settings_get_int(SWITCH_KEY, 1) != 0);
    separator(sys, 3 * ROW_H);
    row_base(sys, 3, G_APP, "Test incoming call", false, test_call_cb, NULL, "Run");
    y += 4 * ROW_H + 18;

    char footer[80];
    snprintf(footer, sizeof(footer), "Mos 0.1  \xe2\x80\xa2  %d apps  \xe2\x80\xa2  SD %s", apps,
             mos_hal_sd_ready() ? "ready" : "missing");
    lv_obj_t* f = mos_label(s_settings, footer, mos_font_caption());
    lv_obj_set_pos(f, MOS_MARGIN, y);

    ESP_LOGI(TAG, "settings: %d apps, height %d", apps, (int)(y + 60));
}

static void rebuild(void) {
    if (!s_settings) return;
    s_fw_stage_label = NULL;
    s_fw_progress_bar = NULL;
    s_fw_percent_label = NULL;
    if (s_view >= SETTINGS_FIRMWARE) {
        lv_obj_clean(s_settings);
        s_toggle.track = NULL;
        s_toggle.knob = NULL;
        rebuild_firmware();
        return;
    }
    if (s_view == SETTINGS_DETAILS) {
        lv_obj_clean(s_settings);
        s_toggle.track = NULL;
        s_toggle.knob = NULL;
        rebuild_details();
        return;
    }
    if (s_view == SETTINGS_CONFIRM) {
        lv_obj_clean(s_settings);
        s_toggle.track = NULL;
        s_toggle.knob = NULL;
        rebuild_confirm();
        return;
    }
    rebuild_list();
}

/* --------------------------------------------------------------- public --- */

void mos_settings_build(lv_obj_t* screen) {
    const int32_t w = panel_w();
    const int32_t h = panel_h();

    s_settings = mos_obj(screen);
    lv_obj_set_pos(s_settings, 0, MOS_SB_H);
    lv_obj_set_size(s_settings, w, h - MOS_SB_H);
    lv_obj_set_style_bg_color(s_settings, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_settings, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_settings, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_settings, LV_DIR_VER);
    lv_obj_add_flag(s_settings, LV_OBJ_FLAG_HIDDEN);
    lv_timer_create(firmware_poll, 250, NULL);
    rebuild();
}

void mos_settings_show(bool show) {
    if (!s_settings) return;
    s_visible = show;
    /* Entering or leaving Settings always starts at the root list. */
    s_view = SETTINGS_LIST;
    s_detail_status[0] = '\0';
    if (show) {
        rebuild();
        lv_obj_clear_flag(s_settings, LV_OBJ_FLAG_HIDDEN);
        lv_obj_scroll_to_y(s_settings, 0, LV_ANIM_OFF);
        mos_display_request_full();
    } else {
        lv_obj_add_flag(s_settings, LV_OBJ_FLAG_HIDDEN);
    }
}

void mos_settings_refresh(void) {
    if (s_visible) rebuild();
}

bool mos_settings_back(void) {
    if (!s_visible || !s_settings) return false;
    if (s_view == SETTINGS_FIRMWARE_CONFIRM || s_view == SETTINGS_FIRMWARE_SOURCES ||
        s_view == SETTINGS_FIRMWARE_ROLE) {
        s_view = fw_back_view();
    } else if (s_view == SETTINGS_FIRMWARE) {
        s_view = SETTINGS_LIST;
    } else if (s_view == SETTINGS_CONFIRM) {
        s_view = SETTINGS_DETAILS;
    } else if (s_view == SETTINGS_DETAILS) {
        s_view = SETTINGS_LIST;
    } else {
        return false;
    }
    s_detail_status[0] = '\0';
    rebuild();
    scroll_top();
    mos_display_request_full();
    return true;
}

bool mos_settings_visible(void) { return s_visible; }
