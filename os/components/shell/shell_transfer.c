/*
 * mOS shell — Transfer (phase 1: files in and out of the device).
 *
 * One surface for the two transports behind "make this a drive":
 *
 *   Network  services/fileshare: an HTTP file manager on the Wi-Fi address,
 *            protected by the 4-digit code shown here. The card stays mounted,
 *            so apps keep working during a transfer. Not available on 4G for
 *            inbound connections: the modem is behind carrier NAT, so the page
 *            says so instead of pretending.
 *   USB      services/usbdisk: the card is handed to a computer over the
 *            cable as a removable drive. Exclusive: the device's /sdcard is
 *            gone and the USB serial console disappears until it is stopped.
 *
 * Closing the page never stops network mode (it keeps serving and the control
 * centre tile stays lit). USB mode is left running too; the page is the way
 * back to it.
 *
 * Layout follows docs/DESIGN.md: 1-bit ink, hairlines, cards at radius 10,
 * inverted buttons for the primary action, no animation. State changes rebuild
 * the page; the poll only re-renders when something visible changed.
 */
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "mos_cellular.h"
#include "mos_fileshare.h"
#include "mos_net.h"
#include "mos_usbdisk.h"
#include "shell_internal.h"

static const char* TAG = "mos_shell.transfer";

/* Optional services, weak like the control centre's hooks: the page still
 * opens (and says "No modem") on an image without cellular. */
extern bool mos_cellular_available(void) __attribute__((weak));
extern int mos_cellular_status(mos_cellular_status_t* out) __attribute__((weak));

#define CARD_X MOS_MARGIN
#define CARD_W 620
#define PAD 16

static lv_obj_t* s_page;
static lv_timer_t* s_poll;
static char s_signature[256];

static int32_t panel_w(void) {
    int32_t w = 684, h = 0;
    mos_hal_display_size(&w, &h);
    return w;
}

/* ------------------------------------------------------------------ helpers -- */

static void hairline(lv_obj_t* parent, int32_t x, int32_t y, int32_t w) {
    lv_obj_t* line = mos_obj(parent);
    lv_obj_set_pos(line, x, y);
    lv_obj_set_size(line, w, 1);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
}

static lv_obj_t* card(lv_obj_t* parent, int32_t y, int32_t h) {
    lv_obj_t* c = mos_obj(parent);
    lv_obj_set_pos(c, CARD_X, y);
    lv_obj_set_size(c, CARD_W, h);
    mos_card_style(c, MOS_CARD_R, 1);
    return c;
}

static lv_obj_t* caption(lv_obj_t* parent, const char* text, int32_t x, int32_t y) {
    lv_obj_t* l = mos_label(parent, text, mos_font_caption());
    lv_obj_set_pos(l, x, y);
    return l;
}

static lv_obj_t* wrap(lv_obj_t* parent, const char* text, int32_t x, int32_t y, int32_t w) {
    lv_obj_t* l = mos_label(parent, text, mos_font_caption());
    lv_obj_set_pos(l, x, y);
    lv_obj_set_width(l, w);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    return l;
}

static lv_obj_t* button(lv_obj_t* parent, const char* text, int32_t x, int32_t y, int32_t w, bool filled,
                        lv_event_cb_t cb) {
    lv_obj_t* b = mos_obj(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, 64);
    mos_card_style(b, MOS_TILE_R, 1);
    if (filled) lv_obj_set_style_bg_color(b, lv_color_black(), 0);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    if (cb != NULL) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* l = mos_label(b, text, mos_font_body());
    if (filled) lv_obj_set_style_text_color(l, lv_color_white(), 0);
    /* Explicit box instead of lv_obj_center(): a freshly created label has no
     * laid-out size yet, so centring it puts a long caption off-centre. */
    lv_obj_set_pos(l, 8, 15);
    lv_obj_set_width(l, w - 16);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    return b;
}

/* -------------------------------------------------------------------- state -- */

static bool usb_busy(mos_usbdisk_state_t st) {
    return st == MOS_USBDISK_STATE_ENABLING || st == MOS_USBDISK_STATE_ACTIVE ||
           st == MOS_USBDISK_STATE_DISABLING || st == MOS_USBDISK_STATE_WAITING;
}

void mos_transfer_status(char* out, size_t cap) {
    if (out == NULL || cap == 0) return;
    const mos_usbdisk_state_t st = mos_usbdisk_state();
    if (st == MOS_USBDISK_STATE_ACTIVE || st == MOS_USBDISK_STATE_WAITING) {
        snprintf(out, cap, "%s", st == MOS_USBDISK_STATE_ACTIVE ? "USB active" : "USB waiting");
    } else if (mos_fileshare_running()) {
        snprintf(out, cap, "Network");
    } else {
        snprintf(out, cap, "Off");
    }
}

static void cell_summary(char* out, size_t cap) {
    out[0] = '\0';
    if (mos_cellular_available == NULL || mos_cellular_status == NULL) {
        snprintf(out, cap, "No modem");
        return;
    }
    if (!mos_cellular_available()) {
        snprintf(out, cap, "No modem");
        return;
    }
    mos_cellular_status_t st;
    memset(&st, 0, sizeof(st));
    if (mos_cellular_status(&st) != 0 || st.state != MOS_CELL_STATE_ONLINE) {
        snprintf(out, cap, "Offline");
        return;
    }
    snprintf(out, cap, "4G %s", st.ip[0] ? st.ip : "carrier NAT");
}

/* --------------------------------------------------------------- callbacks -- */

static void refresh_now(void);

static void done_cb(lv_event_t* e) {
    (void)e;
    mos_transfer_close();
}

#ifndef MOS_MINIMAL
static void start_cb(lv_event_t* e) {
    (void)e;
    const int rc = mos_fileshare_start();
    if (rc != MOS_FILESHARE_OK) {
        switch (rc) {
            case MOS_FILESHARE_ERR_NO_CARD:
                mos_ui_toast("No SD card");
                break;
            case MOS_FILESHARE_ERR_BUSY:
                mos_ui_toast("Stop USB drive mode first");
                break;
            default:
                mos_ui_toast("Could not start file sharing");
                break;
        }
    }
    refresh_now();
}

static void stop_cb(lv_event_t* e) {
    (void)e;
    (void)mos_fileshare_stop();
    refresh_now();
}

#endif
static void usb_cb(lv_event_t* e) {
    (void)e;
    const mos_usbdisk_state_t st = mos_usbdisk_state();
    if (usb_busy(st)) {
        (void)mos_usbdisk_exit();
    } else {
        const int rc = mos_usbdisk_enter();
        if (rc != MOS_USBDISK_OK) {
            mos_ui_toast(rc == MOS_USBDISK_ERR_NO_CARD ? "No SD card" : "Could not start USB drive mode");
        }
    }
    refresh_now();
}

/* ------------------------------------------------------------------- build -- */

static void make_signature(void) {
    char url[48];
    char cell[32];
    char usb[96];
    mos_fileshare_url(url, sizeof(url));
    cell_summary(cell, sizeof(cell));
    snprintf(usb, sizeof(usb), "%s", mos_usbdisk_status_text());
    snprintf(s_signature, sizeof(s_signature), "%d|%d|%s|%s|%s", mos_fileshare_running() ? 1 : 0,
             (int)mos_usbdisk_state(), url, cell, usb);
}

static void build(void) {
    if (s_page == NULL) return;
    lv_obj_clean(s_page);

    const int32_t w = panel_w();
    (void)w;

    lv_obj_t* title = mos_label(s_page, "Transfer", mos_font_title());
    lv_obj_set_pos(title, MOS_MARGIN, 20);
    button(s_page, "Done", w - MOS_MARGIN - 116, 16, 116, false, done_cb);

    /* ---- network ------------------------------------------------------- */
    const bool net = mos_fileshare_running();
    int usb_y = 92;
#ifndef MOS_MINIMAL
    usb_y = 408;
    char url[48];
    mos_fileshare_url(url, sizeof(url));

    lv_obj_t* net_card = card(s_page, 92, 300);
    caption(net_card, "NETWORK  /  HTTP FILE MANAGER", PAD, 14);
    lv_obj_t* u = mos_label(net_card, net ? (url[0] ? url : "No Wi-Fi link") : "File sharing is off",
                            mos_font_body());
    lv_obj_set_pos(u, PAD, 42);
    lv_obj_set_width(u, CARD_W - 2 * PAD);
    lv_label_set_long_mode(u, LV_LABEL_LONG_MODE_DOTS);

    char code[48];
    snprintf(code, sizeof(code), "Access code  %s", mos_fileshare_code());
    lv_obj_t* cl = mos_label(net_card, code, mos_font_title());
    lv_obj_set_pos(cl, PAD, 86);

    if (net) {
        wrap(net_card,
             url[0] ? "Open this address in a browser on a computer on the same Wi-Fi, then enter the code."
                    : "Wi-Fi is not connected. Network transfer needs a Wi-Fi link to this device.",
             PAD, 142, CARD_W - 2 * PAD);
    } else {
        wrap(net_card,
             "Serves the SD card to a browser. The device keeps working during a transfer.",
             PAD, 142, CARD_W - 2 * PAD);
    }

    button(net_card, net ? "Restart" : "Start", PAD, 218, 160, !net, start_cb);
    button(net_card, "Stop", PAD + 176, 218, 160, false, stop_cb);

#endif
    /* ---- USB cable ------------------------------------------------------ */
    const mos_usbdisk_state_t usb = mos_usbdisk_state();

    lv_obj_t* usb_card = card(s_page, usb_y, 300);
    caption(usb_card, "USB CABLE", PAD, 14);
    lv_obj_t* us = mos_label(usb_card, mos_usbdisk_status_text(), mos_font_body());
    lv_obj_set_pos(us, PAD, 42);
    lv_obj_set_width(us, CARD_W - 2 * PAD);
    lv_label_set_long_mode(us, LV_LABEL_LONG_MODE_DOTS);

    if (usb == MOS_USBDISK_STATE_ACTIVE) {
        wrap(usb_card,
             "The computer has the card. Open the drive there, then eject before stopping this. "
             "The USB serial console is off while it is connected.",
             PAD, 86, CARD_W - 2 * PAD);
    } else {
        wrap(usb_card,
             "The computer sees the SD card as a removable drive. This takes the card from the device "
             "and turns off the USB serial console until it is stopped.",
             PAD, 86, CARD_W - 2 * PAD);
    }
    button(usb_card, usb_busy(usb) ? "Stop USB drive" : "Use as USB drive", PAD, 230, 300,
           !usb_busy(usb), usb_cb);

#ifndef MOS_MINIMAL
    /* ---- cellular ------------------------------------------------------- */
    char cell[32];
    cell_summary(cell, sizeof(cell));

    lv_obj_t* cell_card = card(s_page, 724, 186);
    caption(cell_card, "CELLULAR (4G)", PAD, 14);
    lv_obj_t* cl2 = mos_label(cell_card, cell, mos_font_body());
    lv_obj_set_pos(cl2, PAD, 42);
    lv_obj_set_width(cl2, CARD_W - 2 * PAD);
    lv_label_set_long_mode(cl2, LV_LABEL_LONG_MODE_DOTS);
    wrap(cell_card,
         "4G lets the device reach the internet, not the other way round: the carrier puts it behind "
         "NAT, so a computer cannot connect to this address.",
         PAD, 84, CARD_W - 2 * PAD);

#endif
    /* ---- footer --------------------------------------------------------- */
    hairline(s_page, MOS_MARGIN, 926, CARD_W);
    wrap(s_page,
         "Everything here is the SD card: books, music, photos and .mospkg packages all live in the "
         "same tree the device reads.",
         MOS_MARGIN, 944, CARD_W);

    make_signature();
    mos_display_request_full();
    ESP_LOGI(TAG, "built: net=%d usb=%s", net ? 1 : 0, usb_busy(usb) ? "on" : "off");
}

static void refresh_now(void) {
    if (s_page == NULL) return;
    char before[sizeof(s_signature)];
    snprintf(before, sizeof(before), "%s", s_signature);
    make_signature();
    if (strcmp(before, s_signature) != 0) {
        build();
    }
}

static void poll_cb(lv_timer_t* timer) {
    (void)timer;
    refresh_now();
}

/* -------------------------------------------------------------------- API -- */

void mos_transfer_open(void) {
    if (s_page != NULL) return;
    if (mos_shell_overlay_captures_input() || mos_ui_dialog_active() || mos_wifi_visible()) return;

    mos_shell_shade_hide_now();

    int32_t w = 0, h = 0;
    mos_hal_display_size(&w, &h);

    s_page = mos_obj(mos_ui_screen());
    lv_obj_set_pos(s_page, 0, MOS_SB_H);
    lv_obj_set_size(s_page, w, h - MOS_SB_H);
    lv_obj_set_style_bg_color(s_page, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_page, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);

    s_signature[0] = '\0';
    build();
    s_poll = lv_timer_create(poll_cb, 1500, NULL);
    ESP_LOGI(TAG, "opened");
}

bool mos_transfer_close(void) {
    if (s_page == NULL) return false;
    if (s_poll != NULL) {
        lv_timer_delete(s_poll);
        s_poll = NULL;
    }
    lv_obj_delete(s_page);
    s_page = NULL;
    s_signature[0] = '\0';
    mos_settings_refresh();
    mos_display_request_full();
    ESP_LOGI(TAG, "closed");
    return true;
}

bool mos_transfer_visible(void) { return s_page != NULL; }
