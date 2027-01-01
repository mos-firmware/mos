/* Bluetooth headphones page: find a device, tap to connect.
 *
 * The audio chip owns this radio (services/audio). It can only scan in its
 * Bluetooth mode, so searching moves sound off the speaker; leaving the page
 * with nothing connected moves it back. Everything is polled on the UI task and
 * the page repaints only when the visible state changes. Keyboards are a
 * separate radio and do not belong here. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "mos_audio.h"
#include "shell_internal.h"

static const char* TAG = "mos.bt";

#define PAGE_ROWS  8
#define ROW_H      88
#define ROW_PITCH  96
#define LIST_TOP   156
#define POLL_MS    700   /* devices arrive in bursts: one repaint per burst */
#define MODE_WAIT_MS 8000 /* two mode attempts plus the version query */

/* Weak like the control centre's audio hooks: an image without the audio
 * service still links and says so. */
extern int mos_audio_status(mos_audio_status_t* out) __attribute__((weak));
extern int mos_audio_route(mos_audio_chip_route_t route) __attribute__((weak));
extern int mos_audio_bt_scan(void) __attribute__((weak));
extern int mos_audio_bt_connect(const char* address) __attribute__((weak));
extern int mos_audio_bt_list(mos_audio_bt_list_t* out) __attribute__((weak));

static lv_obj_t *page, *message, *list_body, *scan_button, *more_button, *hint;
static lv_timer_t* poll;
static mos_audio_bt_list_t s_list; /* 1.3 KB: static, not on the UI stack */
static mos_audio_status_t s_audio;
static char s_target[13];     /* address tapped last */
static bool s_took_route;     /* this page moved sound off the speaker */
static bool s_want_scan;      /* waiting for Bluetooth mode, then scan */
static bool s_auto_scan;      /* that scan was ours, not a tap on Search */
static bool s_scanned;        /* a scan started since the page opened */
static uint32_t s_want_since;
static int s_first;           /* first row shown, for More */
static const char* s_error;   /* sticky until the next tap */
static uint32_t s_seen_revision;
static bool s_seen_connected;

static bool available(void) {
    return mos_audio_status && mos_audio_route && mos_audio_bt_scan && mos_audio_bt_connect &&
           mos_audio_bt_list;
}

static bool read_audio(void) {
    memset(&s_audio, 0, sizeof(s_audio));
    return available() && mos_audio_status(&s_audio) == MOS_AUDIO_OK;
}

static bool mode_ready(void) {
    return s_audio.ready && s_audio.route == MOS_AUDIO_CHIP_ROUTE_BT &&
           s_audio.chip_mode == MOS_AUDIO_CHIP_ROUTE_BT;
}

static bool connected(void) { return mode_ready() && s_audio.bt_connected; }

const char* mos_bluetooth_state_text(void) {
    if (!read_audio()) return "Unavailable";
    if (s_audio.route != MOS_AUDIO_CHIP_ROUTE_BT) return "Off";
    return connected() ? "Connected" : "On";
}

bool mos_bluetooth_visible(void) { return page != NULL; }

static void set_text(lv_obj_t* label, const char* text) {
    if (label && strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}

static void update_message(void) {
    char text[96];
    if (s_error) {
        set_text(message, s_error);
    } else if (s_want_scan) {
        set_text(message, "Turning on Bluetooth...");
    } else if (s_list.state == MOS_AUDIO_BT_CONNECTING) {
        set_text(message, "Connecting...");
    } else if (s_list.state == MOS_AUDIO_BT_SCANNING) {
        set_text(message, "Searching...");
    } else if (s_list.state == MOS_AUDIO_BT_CONNECT_FAILED) {
        set_text(message, "Could not connect. Check pairing mode and tap again.");
    } else if (connected()) {
        snprintf(text, sizeof(text), "Connected to %s",
                 s_audio.bt_device[0] ? s_audio.bt_device : "your device");
        set_text(message, text);
    } else if (s_list.state == MOS_AUDIO_BT_SCAN_FAILED) {
        set_text(message, "Search did not finish. Try again.");
    } else if (s_scanned && s_list.count == 0) {
        set_text(message, "Nothing found. Check pairing mode and search again.");
    } else if (s_list.count > 0) {
        set_text(message, "Tap a device to connect.");
    } else {
        set_text(message, "Searching stops sound on the speaker.");
    }
}

/* ---------------------------------------------------------------- rows ----- */

static void build_rows(void);

static void row_cb(lv_event_t* e) {
    const int index = (int)(intptr_t)lv_event_get_user_data(e) - 1;
    if (index < 0 || index >= s_list.count) return;
    char address[sizeof(s_target)];
    snprintf(address, sizeof(address), "%s", s_list.devices[index].address);
    const int rc = mos_audio_bt_connect(address);
    s_error = NULL;
    if (rc == MOS_AUDIO_OK) {
        snprintf(s_target, sizeof(s_target), "%s", address);
        s_want_scan = false;
        ESP_LOGI(TAG, "connect requested");
    } else if (rc == MOS_AUDIO_EBUSY) {
        s_error = "Busy. Wait a moment and tap again.";
    } else {
        s_error = "Bluetooth is off. Search again.";
    }
    mos_audio_bt_list(&s_list);
    update_message();
}

static void build_rows(void) {
    lv_obj_clean(list_body);
    if (s_first >= s_list.count) s_first = 0;
    int shown = s_list.count - s_first;
    if (shown > PAGE_ROWS) shown = PAGE_ROWS;
    for (int i = 0; i < shown; ++i) {
        const mos_audio_bt_device_t* dev = &s_list.devices[s_first + i];
        lv_obj_t* row = mos_obj(list_body);
        lv_obj_set_pos(row, 0, i * ROW_PITCH);
        lv_obj_set_size(row, LV_PCT(100), ROW_H);
        mos_card_style(row, MOS_TILE_R, 1);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, row_cb, LV_EVENT_CLICKED, (void*)(intptr_t)(s_first + i + 1));

        lv_obj_t* name = mos_label(row, dev->name[0] ? dev->name : "Unnamed device", mos_font_body());
        lv_obj_set_pos(name, 20, 10);
        lv_obj_set_width(name, 560);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);

        /* The address tells apart devices with the same name or none. */
        char detail[48];
        const char* a = dev->address;
        snprintf(detail, sizeof(detail), "%.2s:%.2s:%.2s:%.2s:%.2s:%.2s%s", a, a + 2, a + 4, a + 6,
                 a + 8, a + 10,
                 connected() && strcmp(a, s_target) == 0 ? "  /  Connected" : "");
        lv_obj_set_pos(mos_label(row, detail, mos_font_caption()), 20, 46);
    }
    const int y = LIST_TOP + shown * ROW_PITCH + 20;
    lv_obj_set_pos(scan_button, MOS_MARGIN, y);
    lv_obj_set_pos(more_button, 354, y);
    if (s_list.count > PAGE_ROWS) lv_obj_clear_flag(more_button, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(more_button, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(hint, MOS_MARGIN, y + 88);
}

/* ---------------------------------------------------------------- scan ----- */

static void try_scan(void) {
    if (!mode_ready()) {
        if (lv_tick_elaps(s_want_since) > MODE_WAIT_MS) {
            s_want_scan = false;
            s_error = "Could not turn on Bluetooth. Try again.";
        }
        return;
    }
    const int rc = mos_audio_bt_scan();
    s_want_scan = false;
    if (rc == MOS_AUDIO_OK) {
        s_scanned = true;
        s_first = 0;
        ESP_LOGI(TAG, "scan started");
    } else {
        s_error = "Busy. Wait a moment and search again.";
    }
}

static void start_scan(bool automatic) {
    s_error = NULL;
    if (!read_audio()) {
        s_error = "Bluetooth audio is unavailable.";
        return;
    }
    if (s_list.state == MOS_AUDIO_BT_SCANNING || s_want_scan) return;
    if (s_list.state == MOS_AUDIO_BT_CONNECTING) {
        s_error = "Still connecting. Wait a moment.";
        return;
    }
    if (!mode_ready()) {
        const bool from_speaker = s_audio.route != MOS_AUDIO_CHIP_ROUTE_BT;
        if (mos_audio_route(MOS_AUDIO_CHIP_ROUTE_BT) != MOS_AUDIO_OK) {
            s_error = "Audio is busy. Try again.";
            return;
        }
        if (from_speaker) s_took_route = true;
    }
    s_want_scan = true;
    s_auto_scan = automatic;
    s_want_since = lv_tick_get();
}

static void refresh(lv_timer_t* timer) {
    (void)timer;
    if (!read_audio()) return;
    if (s_want_scan) {
        /* A remembered headset can reconnect by itself as the mode comes up. */
        if (connected() && s_auto_scan) s_want_scan = false;
        else try_scan();
    }
    mos_audio_bt_list(&s_list);
    if (s_list.revision != s_seen_revision || connected() != s_seen_connected) {
        s_seen_revision = s_list.revision;
        s_seen_connected = connected();
        if (s_seen_connected) s_error = NULL;
        build_rows();
    }
    update_message();
}

static void scan_cb(lv_event_t* e) {
    (void)e;
    start_scan(false);
    update_message();
}

static void more_cb(lv_event_t* e) {
    (void)e;
    s_first += PAGE_ROWS;
    build_rows();
}

/* ---------------------------------------------------------------- page ----- */

bool mos_bluetooth_close(void) {
    if (!page) return false;
    if (poll) lv_timer_delete(poll);
    poll = NULL;
    lv_obj_delete(page);
    page = message = list_body = scan_button = more_button = hint = NULL;
    /* Do not strand sound on a radio nobody is listening to. A connect still
     * in flight keeps Bluetooth on; the control centre can switch it back. */
    if (s_took_route && read_audio()) {
        mos_audio_bt_list(&s_list);
        if (!connected() && s_list.state != MOS_AUDIO_BT_CONNECTING &&
            mos_audio_route(MOS_AUDIO_CHIP_ROUTE_LOCAL) != MOS_AUDIO_OK) {
            mos_ui_toast("Sound is still on Bluetooth.");
        }
    }
    s_took_route = false;
    s_want_scan = false;
    s_error = NULL;
    mos_settings_refresh();
    mos_ui_refresh_chrome();
    mos_display_request_full();
    return true;
}

static void back_cb(lv_event_t* e) {
    (void)e;
    mos_bluetooth_close();
}

static lv_obj_t* button(const char* text, int x, int y, int w, lv_event_cb_t cb) {
    lv_obj_t* b = mos_obj(page);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, 68);
    mos_card_style(b, MOS_TILE_R, 2);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_center(mos_label(b, text, mos_font_body()));
    return b;
}

void mos_bluetooth_open(void) {
    if (page || mos_shell_overlay_captures_input() || mos_ui_dialog_active()) return;
    mos_shell_shade_hide_now();
    int32_t w = 0, h = 0;
    mos_hal_display_size(&w, &h);
    const int width = w - 2 * MOS_MARGIN;
    page = mos_obj(mos_ui_screen());
    lv_obj_set_pos(page, 0, MOS_SB_H);
    lv_obj_set_size(page, w, h - MOS_SB_H);
    lv_obj_add_flag(page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(page, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_pos(mos_label(page, "Headphones", mos_font_title()), MOS_MARGIN, 32);
    button("Done", w - MOS_MARGIN - 138, 20, 138, back_cb);
    message = mos_label(page, "", mos_font_caption());
    lv_obj_set_pos(message, MOS_MARGIN, 104);
    lv_obj_set_width(message, width);
    list_body = mos_obj(page);
    lv_obj_set_pos(list_body, MOS_MARGIN, LIST_TOP);
    lv_obj_set_size(list_body, width, PAGE_ROWS * ROW_PITCH);
    scan_button = button("Search", MOS_MARGIN, 0, 298, scan_cb);
    more_button = button("More devices", 354, 0, 298, more_cb);
    hint = mos_label(page, "Put headphones or a speaker in pairing mode first.", mos_font_caption());

    s_took_route = s_want_scan = s_scanned = false;
    s_error = NULL;
    s_first = 0;
    s_target[0] = '\0';
    memset(&s_list, 0, sizeof(s_list));
    if (!read_audio()) {
        s_error = "Bluetooth audio is unavailable.";
    } else {
        mos_audio_bt_list(&s_list);
        /* Search at once, unless that would cut off something playing or
         * disturb a working connection. */
        if (!connected() && !(s_audio.playing && !s_audio.paused)) start_scan(true);
    }
    s_seen_revision = s_list.revision;
    s_seen_connected = connected();
    build_rows();
    update_message();
    poll = lv_timer_create(refresh, POLL_MS, NULL);
    mos_display_request_full();
}
