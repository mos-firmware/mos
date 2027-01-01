/* System Wi-Fi page: nearby networks first, the password form second.
 * Credentials stay out of app widgets and settings.
 *
 * The scan blocks for one to three seconds, so it runs on a worker task and
 * hands the list over with a release/acquire pair; the page's LVGL timer
 * consumes it on the UI task. Rows point at the UI's own copy (s_view), never
 * at the hand-off buffer the worker rewrites on the next scan. */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "mos_net.h"
#include "shell_internal.h"

static const char* TAG = "mos.wifi";

#define LIST_ROWS  8      /* strongest networks shown; no scrolling row list */
#define ROW_H      88
#define ROW_PITCH  96
#define LIST_TOP   156
#define POLL_FAST  300    /* ms while a scan is in flight */
#define POLL_SLOW  1500

enum { SCAN_IDLE = 0, SCAN_RUNNING, SCAN_READY, SCAN_FAILED };

static lv_obj_t *page, *list_view, *form_view, *list_body;
static lv_obj_t *ssid, *password, *keyboard, *message, *networks_button;
static lv_obj_t *scan_button, *manual_button, *list_hint;
static lv_obj_t *saved_view, *saved_button, *notice;
static mos_net_wifi_saved_t saved;
static bool viewing_saved;
static lv_timer_t* poll;
static int last_state;
static uint32_t last_revision;
static bool validation_error;
static bool view_is_list = true;
static bool scanning, scan_error, list_empty;

static atomic_int s_scan = SCAN_IDLE;
static mos_net_wifi_ap_t s_found[LIST_ROWS]; /* worker -> UI hand-off */
static int s_found_count;
static mos_net_wifi_ap_t s_view[LIST_ROWS];  /* the rows read this copy */
static int s_view_count;

static const char* state_name(int state) {
    switch (state) {
        case MOS_NET_WIFI_CONNECTED: return "Connected";
        case MOS_NET_WIFI_CONNECTING: return "Connecting";
        case MOS_NET_WIFI_RETRYING: return "Retrying";
        case MOS_NET_WIFI_FAILED: return "Check name and password";
        case MOS_NET_WIFI_OFF: return "Off";
        default: return "Unavailable";
    }
}

static int state_now(void) {
    mos_net_wifi_status_t st;
    return mos_net_wifi_status(&st) == MOS_NET_OK ? (int)st.state : -1;
}

const char* mos_wifi_state_text(void) { return state_name(state_now()); }
bool mos_wifi_connected(void) { return state_now() == MOS_NET_WIFI_CONNECTED; }
bool mos_wifi_visible(void) { return page != NULL; }

static const char* auth_text(mos_net_wifi_auth_t auth) {
    switch (auth) {
        case MOS_NET_WIFI_AUTH_OPEN: return "Open - no password";
        case MOS_NET_WIFI_AUTH_WEP: return "WEP - not supported";
        case MOS_NET_WIFI_AUTH_WPA: return "WPA";
        case MOS_NET_WIFI_AUTH_WPA2: return "WPA2";
        case MOS_NET_WIFI_AUTH_WPA3: return "WPA3";
        case MOS_NET_WIFI_AUTH_ENTERPRISE: return "Enterprise - not supported";
        default: return "Unknown security";
    }
}

/* mos_net_wifi_connect() requires a WPA2-PSK password, so rows that cannot
 * join are labelled and refused instead of opening a form that cannot work. */
static bool joinable(mos_net_wifi_auth_t auth) {
    return auth == MOS_NET_WIFI_AUTH_WPA || auth == MOS_NET_WIFI_AUTH_WPA2 ||
           auth == MOS_NET_WIFI_AUTH_WPA3;
}

static bool is_saved(const char* name) {
    for (unsigned i = 0; i < saved.count; ++i)
        if (!strcmp(name, saved.ssid[i])) return true;
    return false;
}

static void update_notice(void) {
    if (!notice || !ssid) return;
    const char* name = lv_textarea_get_text(ssid);
    if (is_saved(name)) {
        lv_label_set_text(notice, "Joining updates the saved password.");
    } else if (saved.count == MOS_NET_WIFI_SAVED_MAX) {
        lv_label_set_text_fmt(notice, "Joining replaces %s", saved.ssid[saved.count - 1]);
    } else {
        lv_label_set_text(notice, "WPA2 or WPA3 password required.");
    }
}

static void build_saved(void);
static void show_form(void);
static void show_list(void);

/* --------------------------------------------------------------- message -- */

static void update_message(void) {
    if (!message || validation_error) return; /* an error keeps its text */
    char text[96];
    mos_net_wifi_status_t st = {0};
    mos_net_wifi_status(&st);
    if (st.state == MOS_NET_WIFI_CONNECTED && st.save_failed) {
        lv_label_set_text(message, "Connected, but could not save network.");
        return;
    }
    if (viewing_saved) {
        lv_label_set_text(message, saved.count ? "Saved networks" : "No saved networks");
        return;
    }
    if (!view_is_list || st.state == MOS_NET_WIFI_FAILED) {
        lv_label_set_text(message, state_name(state_now()));
        return;
    }
    if (scanning) {
        lv_label_set_text(message, "Searching for networks...");
        return;
    }
    if (scan_error) {
        lv_label_set_text(message, "Could not search. Try again.");
        return;
    }
    if (list_empty) {
        lv_label_set_text(message, "No networks found. Search again.");
        return;
    }
    if (st.state == MOS_NET_WIFI_CONNECTED && st.ssid[0]) {
        snprintf(text, sizeof(text), "Connected to %s", st.ssid);
    } else {
        snprintf(text, sizeof(text), "%s", state_name(state_now()));
    }
    lv_label_set_text(message, text);
}

/* ------------------------------------------------------------ scan state -- */

static void build_rows(void);

/* The two actions sit under the last row, so a short list does not leave a
 * hole in the page and a full one still fits above the panel edge. */
static void layout_actions(void) {
    int y = LIST_TOP + s_view_count * ROW_PITCH + 20;
    if (scan_button) lv_obj_set_pos(scan_button, MOS_MARGIN, y);
    if (manual_button) lv_obj_set_pos(manual_button, 354, y);
    if (list_hint) lv_obj_set_pos(list_hint, MOS_MARGIN, y + 88);
}

/* Assumes the caller observed SCAN_READY. Copies while the worker is idle and
 * returns the hand-off to IDLE so the next scan can start. */
static void publish_ready(void) {
    int n = s_found_count;
    if (n < 0) n = 0;
    if (n > LIST_ROWS) n = LIST_ROWS;
    if (n > 0) memcpy(s_view, s_found, sizeof(s_view[0]) * (size_t)n);
    s_view_count = n;
    list_empty = n == 0;
    atomic_store_explicit(&s_scan, SCAN_IDLE, memory_order_release);
    build_rows();
    if (n == 0) {
        ESP_LOGW(TAG, "list: no networks");
    } else {
        ESP_LOGI(TAG, "list: %d network(s)", n);
        for (int i = 0; i < n; ++i) {
            ESP_LOGI(TAG, "  net %d: \"%s\" %d dBm ch %u", i, s_view[i].ssid,
                     (int)s_view[i].rssi, (unsigned)s_view[i].channel);
        }
    }
}

static void scan_worker(void* arg) {
    (void)arg;
    mos_net_wifi_ap_t found[LIST_ROWS];
    int n = mos_net_wifi_scan(found, LIST_ROWS);
    if (n < 0) {
        ESP_LOGW(TAG, "scan failed: %d", n);
        atomic_store_explicit(&s_scan, SCAN_FAILED, memory_order_release);
        return;
    }
    if (n > LIST_ROWS) n = LIST_ROWS;
    if (n > 0) memcpy(s_found, found, sizeof(found[0]) * (size_t)n);
    s_found_count = n;
    atomic_store_explicit(&s_scan, SCAN_READY, memory_order_release);
}

static void start_scan(void) {
    if (atomic_load_explicit(&s_scan, memory_order_acquire) == SCAN_RUNNING) return;
    atomic_store_explicit(&s_scan, SCAN_RUNNING, memory_order_release);
    scanning = true;
    scan_error = false;
    list_empty = false;
    if (!mos_shell_worker_start(scan_worker, "mos_wifi_scan", 4096, NULL)) {
        ESP_LOGW(TAG, "no worker for the scan");
        atomic_store_explicit(&s_scan, SCAN_FAILED, memory_order_release);
    }
    if (poll) lv_timer_set_period(poll, POLL_FAST);
}

/* ---------------------------------------------------------------- rows ----- */

static void row_cb(lv_event_t* e) {
    int index = (int)(intptr_t)lv_event_get_user_data(e) - 1;
    if (index < 0 || index >= s_view_count) return;
    const mos_net_wifi_ap_t* ap = &s_view[index];
    if (!joinable(ap->auth)) {
        char text[96];
        if (ap->auth == MOS_NET_WIFI_AUTH_OPEN) {
            snprintf(text, sizeof(text), "%s is open. mOS needs WPA2 or WPA3.", ap->ssid);
        } else {
            snprintf(text, sizeof(text), "%s: %s.", ap->ssid, auth_text(ap->auth));
        }
        validation_error = true;
        lv_label_set_text(message, text);
        return;
    }
    ESP_LOGI(TAG, "pick \"%s\" (%d dBm, %s)", ap->ssid, (int)ap->rssi, auth_text(ap->auth));
    if (is_saved(ap->ssid)) {
        validation_error = mos_net_wifi_connect_saved(ap->ssid) != MOS_NET_OK;
        if (validation_error) lv_label_set_text(message, "Could not join saved network.");
        else {
            last_state = -2;
            update_message();
        }
        return;
    }
    lv_textarea_set_text(ssid, ap->ssid);
    lv_textarea_set_text(password, "");
    show_form();
}

static void build_rows(void) {
    if (!list_body) return;
    lv_obj_clean(list_body);
    for (int i = 0; i < s_view_count; ++i) {
        lv_obj_t* row = mos_obj(list_body);
        lv_obj_set_pos(row, 0, i * ROW_PITCH);
        lv_obj_set_size(row, LV_PCT(100), ROW_H);
        mos_card_style(row, MOS_TILE_R, 1);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, row_cb, LV_EVENT_CLICKED, (void*)(intptr_t)(i + 1));

        lv_obj_t* name = mos_label(row, s_view[i].ssid, mos_font_body());
        lv_obj_set_pos(name, 20, 10);
        lv_obj_set_width(name, 430);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);

        char detail[64];
        snprintf(detail, sizeof(detail), "%s%s", auth_text(s_view[i].auth),
                 is_saved(s_view[i].ssid) ? "  /  Saved" : "");
        lv_obj_t* meta = mos_label(row, detail, mos_font_caption());
        lv_obj_set_pos(meta, 20, 46);
        lv_obj_set_width(meta, 470);
        lv_label_set_long_mode(meta, LV_LABEL_LONG_MODE_DOTS);

        char signal[16];
        snprintf(signal, sizeof(signal), "%d dBm", (int)s_view[i].rssi);
        lv_obj_t* level = mos_label(row, signal, mos_font_caption());
        lv_obj_align(level, LV_ALIGN_RIGHT_MID, -20, 0);
    }
    layout_actions();
}

/* ---------------------------------------------------------------- views ---- */

static void show_form(void) {
    lv_obj_add_flag(saved_button, LV_OBJ_FLAG_HIDDEN);
    update_notice();
    view_is_list = false;
    validation_error = false;
    if (list_view) lv_obj_add_flag(list_view, LV_OBJ_FLAG_HIDDEN);
    if (form_view) lv_obj_clear_flag(form_view, LV_OBJ_FLAG_HIDDEN);
    if (networks_button) lv_obj_clear_flag(networks_button, LV_OBJ_FLAG_HIDDEN);
    if (keyboard) {
        lv_obj_clear_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
        if (password) lv_keyboard_set_textarea(keyboard, password);
        if (ssid) lv_obj_set_style_border_width(ssid, 1, 0);
        if (password) lv_obj_set_style_border_width(password, 3, 0);
    }
    update_message();
    if (poll) lv_timer_set_period(poll, scanning ? POLL_FAST : POLL_SLOW);
}

static void show_list(void) {
    viewing_saved = false;
    lv_obj_add_flag(saved_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(saved_button, LV_OBJ_FLAG_HIDDEN);
    lv_textarea_set_text(password, "");
    mos_net_wifi_saved(&saved);
    build_rows();
    view_is_list = true;
    validation_error = false;
    if (form_view) lv_obj_add_flag(form_view, LV_OBJ_FLAG_HIDDEN);
    if (keyboard) {
        lv_keyboard_set_textarea(keyboard, NULL);
        lv_obj_add_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
    }
    if (list_view) lv_obj_clear_flag(list_view, LV_OBJ_FLAG_HIDDEN);
    if (networks_button) lv_obj_add_flag(networks_button, LV_OBJ_FLAG_HIDDEN);
    update_message();
    if (poll) lv_timer_set_period(poll, scanning ? POLL_FAST : POLL_SLOW);
}

static void networks_cb(lv_event_t* e) {
    (void)e;
    show_list();
}

static void manual_cb(lv_event_t* e) {
    (void)e;
    if (ssid) lv_textarea_set_text(ssid, "");
    if (password) lv_textarea_set_text(password, "");
    show_form();
}

static void scan_cb(lv_event_t* e) {
    (void)e;
    validation_error = false;
    start_scan();
    update_message();
}

static void refresh(lv_timer_t* timer) {
    (void)timer;
    bool changed = false;
    mos_net_wifi_status_t st = {0};
    int state = mos_net_wifi_status(&st) == MOS_NET_OK ? (int)st.state : -1;
    if (state != last_state || last_revision != st.saved_revision) {
        last_revision = st.saved_revision;
        last_state = state;
        mos_net_wifi_saved(&saved);
        build_rows();
        if (viewing_saved) build_saved();
        else if (!view_is_list) update_notice();
        changed = true;
    }
    int scan = atomic_load_explicit(&s_scan, memory_order_acquire);
    if (scan == SCAN_READY) {
        publish_ready();
        scanning = false;
        scan_error = false;
        changed = true;
    } else if (scan == SCAN_FAILED) {
        atomic_store_explicit(&s_scan, SCAN_IDLE, memory_order_release);
        scanning = false;
        scan_error = true;
        changed = true;
    }
    if (changed) {
        if (!validation_error) update_message();
        mos_ui_refresh_chrome();
        if (poll) lv_timer_set_period(poll, scanning ? POLL_FAST : POLL_SLOW);
    }
}

bool mos_wifi_close(void) {
    if (!page) return false;
    if (poll) lv_timer_delete(poll);
    poll = NULL;
    lv_keyboard_set_textarea(keyboard, NULL);
    lv_textarea_set_text(password, "");
    lv_obj_delete(page);
    saved_view = saved_button = notice = NULL;
    viewing_saved = false;
    page = list_view = form_view = list_body = NULL;
    ssid = password = keyboard = message = networks_button = NULL;
    scan_button = manual_button = list_hint = NULL;
    scanning = false;
    scan_error = false;
    validation_error = false;
    view_is_list = true;
    mos_settings_refresh();
    mos_ui_refresh_chrome();
    mos_display_request_full();
    return true;
}

static void back_cb(lv_event_t* e) {
    (void)e;
    mos_wifi_close();
}

/* ---------------------------------------------------------------- form ----- */

static void select_field(lv_obj_t* field_obj) {
    lv_keyboard_set_textarea(keyboard, field_obj);
    lv_obj_set_style_border_width(ssid, field_obj == ssid ? 3 : 1, 0);
    lv_obj_set_style_border_width(password, field_obj == password ? 3 : 1, 0);
}

static void focus_cb(lv_event_t* e) {
    select_field(lv_event_get_target(e));
}

static void edit_cb(lv_event_t* e) {
    if (lv_event_get_target(e) == ssid) update_notice();
    if (validation_error) {
        validation_error = false;
        update_message();
    }
}

static void join_cb(lv_event_t* e) {
    (void)e;
    const char* name = lv_textarea_get_text(ssid);
    const char* key = lv_textarea_get_text(password);
    size_t len = strlen(key);
    if (!*name || strlen(name) > 32) {
        validation_error = true;
        lv_label_set_text(message, "Enter a network name (1-32 bytes)");
        select_field(ssid);
        return;
    }
    if (len < 8 || len > 64 || (len == 64 && strspn(key, "0123456789abcdefABCDEF") != 64)) {
        validation_error = true;
        lv_label_set_text(message, "Use 8-63 characters or 64 hex digits");
        select_field(password);
        return;
    }
    mos_net_wifi_saved_t latest;
    mos_net_wifi_saved(&latest);
    if (memcmp(&latest, &saved, sizeof(saved))) {
        saved = latest;
        update_notice();
        validation_error = true;
        lv_label_set_text(message, "Saved list changed. Check and tap again.");
        return;
    }
    int rc = mos_net_wifi_connect(name, key);
    lv_textarea_set_text(password, "");
    if (rc != MOS_NET_OK) {
        validation_error = true;
        lv_label_set_text(message, "Could not join. Check Wi-Fi settings.");
        return;
    }
    validation_error = false;
    last_state = -2;
    refresh(NULL);
}

static void ready_cb(lv_event_t* e) {
    if (lv_event_get_target(e) == ssid) select_field(password);
    else join_cb(e);
}

static lv_obj_t* field(lv_obj_t* parent, const char* title, int y, int width, bool secret) {
    lv_obj_set_pos(mos_label(parent, title, mos_font_caption()), MOS_MARGIN, y);
    lv_obj_t* ta = lv_textarea_create(parent);
    lv_obj_set_pos(ta, MOS_MARGIN, y + 40);
    lv_obj_set_width(ta, width);
    lv_obj_set_style_text_font(ta, mos_font_body(), 0);
    lv_obj_set_style_text_color(ta, lv_color_black(), 0);
    lv_obj_set_style_anim_duration(ta, 0, LV_PART_CURSOR);
    lv_obj_set_style_pad_all(ta, 18, 0);
    lv_obj_set_style_border_color(ta, lv_color_black(), 0);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_max_length(ta, secret ? 64 : 32);
    if (secret) {
        lv_textarea_set_password_show_time(ta, 0);
        lv_textarea_set_password_bullet(ta, "*");
        lv_textarea_set_password_mode(ta, true);
    }
    lv_obj_add_event_cb(ta, focus_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(ta, edit_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(ta, ready_cb, LV_EVENT_READY, NULL);
    return ta;
}

static lv_obj_t* button(lv_obj_t* parent, const char* text, int x, int y, int w, lv_event_cb_t cb) {
    lv_obj_t* b = mos_obj(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, 68);
    mos_card_style(b, MOS_TILE_R, 2);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_center(mos_label(b, text, mos_font_body()));
    return b;
}

static void saved_action(lv_event_t* e) {
    const char* name = lv_event_get_user_data(e);
    int rc = name ? mos_net_wifi_forget_saved(name) : mos_net_wifi_disconnect();
    validation_error = rc != MOS_NET_OK;
    if (validation_error) {
        lv_label_set_text(message, name ? "Could not forget network." : "Could not disconnect.");
        return;
    }
    mos_net_wifi_saved(&saved);
    build_saved();
    update_message();
}

static void build_saved(void) {
    lv_obj_clean(saved_view);
    mos_net_wifi_status_t st = {0};
    mos_net_wifi_status(&st);
    bool connected = st.state == MOS_NET_WIFI_CONNECTED;
    for (unsigned i = 0; i < saved.count; ++i) {
        int y = LIST_TOP + (int)i * 116;
        lv_obj_t* label = mos_label(saved_view, saved.ssid[i], mos_font_body());
        lv_obj_set_pos(label, MOS_MARGIN, y);
        lv_obj_set_width(label, 430);
        lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
        if (connected && !strcmp(st.ssid, saved.ssid[i]))
            lv_obj_set_pos(mos_label(saved_view, "Connected", mos_font_caption()), MOS_MARGIN, y + 42);
        lv_obj_t* forget = button(saved_view, "Forget", 500, y, 150, NULL);
        lv_obj_add_event_cb(forget, saved_action, LV_EVENT_CLICKED, saved.ssid[i]);
    }
    if (connected) button(saved_view, "Disconnect", MOS_MARGIN, LIST_TOP + saved.count * 116, 298, saved_action);
}

static void saved_cb(lv_event_t* e) {
    (void)e;
    viewing_saved = true;
    validation_error = false;
    lv_obj_add_flag(list_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(saved_button, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(networks_button, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(saved_view, LV_OBJ_FLAG_HIDDEN);
    mos_net_wifi_saved(&saved);
    build_saved();
    update_message();
}

void mos_wifi_open(void) {
    if (page || mos_shell_overlay_captures_input() || mos_ui_dialog_active()) return;
    mos_shell_shade_hide_now();
    int32_t w = 0, h = 0;
    mos_hal_display_size(&w, &h);
    int width = w - 2 * MOS_MARGIN;
    page = mos_obj(mos_ui_screen());
    lv_obj_set_pos(page, 0, MOS_SB_H);
    lv_obj_set_size(page, w, h - MOS_SB_H);
    lv_obj_add_flag(page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(page, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_pos(mos_label(page, "Wi-Fi", mos_font_title()), MOS_MARGIN, 32);
    button(page, "Done", w - MOS_MARGIN - 138, 20, 138, back_cb);
    networks_button = button(page, "Networks", w - MOS_MARGIN - 138 - 8 - 150, 20, 150, networks_cb);
    mos_net_wifi_saved(&saved);
    saved_button = button(page, "Saved", w - MOS_MARGIN - 296, 20, 150, saved_cb);
    saved_view = mos_obj(page);
    lv_obj_set_size(saved_view, w, h - MOS_SB_H);
    lv_obj_add_flag(saved_view, LV_OBJ_FLAG_HIDDEN);
    message = mos_label(page, "", mos_font_caption());
    lv_obj_set_pos(message, MOS_MARGIN, 104);
    lv_obj_set_width(message, width);

    /* Nearby networks. Rows are built only from scan results. */
    list_view = mos_obj(page);
    lv_obj_set_pos(list_view, 0, 0);
    lv_obj_set_size(list_view, w, h - MOS_SB_H);
    list_body = mos_obj(list_view);
    lv_obj_set_pos(list_body, MOS_MARGIN, LIST_TOP);
    lv_obj_set_size(list_body, width, LIST_ROWS * ROW_PITCH);
    scan_button = button(list_view, "Search again", MOS_MARGIN, 0, 298, scan_cb);
    manual_button = button(list_view, "Enter manually", w - MOS_MARGIN - 298, 0, 298, manual_cb);
    list_hint = mos_label(list_view, "2.4 GHz only. Tap a saved network to join.",
                          mos_font_caption());
    layout_actions();

    /* The manual form (unchanged geometry, now one tap away). */
    form_view = mos_obj(page);
    lv_obj_set_pos(form_view, 0, 0);
    lv_obj_set_size(form_view, w, h - MOS_SB_H);
    ssid = field(form_view, "Network name (2.4 GHz)", 188, width, false);
    password = field(form_view, "Password", 352, width, true);
    button(form_view, "Save and join", MOS_MARGIN, 508, width, join_cb);
    notice = mos_label(form_view, "", mos_font_caption());
    lv_obj_set_pos(notice, MOS_MARGIN, 596);
    lv_obj_set_width(notice, width);

    keyboard = mos_keyboard_create(page);
    lv_obj_set_size(keyboard, w, mos_keyboard_height(h - MOS_SB_H));
    lv_obj_align(keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_event_cb(keyboard, back_cb, LV_EVENT_CANCEL, NULL);

    /* Open on the list. Results left ready by a scan that finished while the
     * page was closed are shown at once; a fresh sweep always follows. */
    view_is_list = true;
    lv_obj_add_flag(form_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(networks_button, LV_OBJ_FLAG_HIDDEN);
    poll = lv_timer_create(refresh, POLL_FAST, NULL);
    int scan = atomic_load_explicit(&s_scan, memory_order_acquire);
    if (scan == SCAN_READY) {
        publish_ready();
        scan = SCAN_IDLE;
    }
    if (scan == SCAN_RUNNING) scanning = true;
    else start_scan();
    last_state = -2;
    update_message();
    mos_display_request_full();
}
