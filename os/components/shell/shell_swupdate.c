/* Settings > Software update: one page for updating mOS itself.
 *
 * The Wi-Fi updater (runtime mos_update.c) puts a newer build in /firmwares
 * on the SD card. This page names the running and the waiting build, installs
 * the waiting one through the verified firmware worker (Update mOS from SD,
 * without picking a file), and keeps the user informed the whole way:
 *
 *   overview  -> confirm -> progress (worker stages and percent)
 *             -> hand-off screen, drawn with a full refresh when the worker
 *                reaches MOS_FIRMWARE_STAGE_HANDOFF and waits 3 s.
 *
 * The recovery app that writes the new mOS has no display code; e-ink keeps
 * the hand-off screen on show for those ~2 minutes. The target build is saved
 * first ("update.fw_target"), so the next boot can say whether it worked
 * (mos_swupdate_boot_report()). The page cannot be closed while the worker
 * runs. */
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "mos_firmware.h"
#include "mos_runtime.h"
#include "mos_services.h"
#include "shell_internal.h"

static const char* TAG = "mos.swupdate";

#define SWU_TARGET_KEY "update.fw_target" /* "<elf12> <tag>" while installing */
#define SWU_RUNNING_KEY "update.fw_running" /* "<elf12> <tag>" of the build last installed */
#define SWU_PREVIOUS_KEY "update.fw_previous" /* SWU_RUNNING_KEY when an install started */
#define SWU_POLL_MS 500
#define SWU_REDRAW_STEP 5 /* percent between progress redraws */

typedef enum { SWU_OVERVIEW, SWU_CONFIRM, SWU_PROGRESS, SWU_HANDOFF, SWU_FAILED } swu_view_t;

static lv_obj_t* s_page;
static lv_timer_t* s_poll;
static swu_view_t s_view;
static bool s_started;        /* this page started the worker */
static bool s_checking;       /* a Check for updates this page asked for */
static lv_obj_t* s_bar;
static lv_obj_t* s_stage;
static lv_obj_t* s_percent;
static int s_shown_percent;
static char s_fail_text[160];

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

/* "mOS-20261220-1154" -> "2026-12-20 11:54", and "mOS-20261220-1154+hl-20261221"
 * (the server adds the build file's name) -> "2026-12-20 11:54 (hl-20261221)";
 * anything else is shown as is. */
static void pretty_tag(const char* tag, char* out, size_t cap) {
    const size_t n = strlen(tag);
    if (n >= 17 && strncmp(tag, "mOS-", 4) == 0 && tag[12] == '-' &&
        (n == 17 || (tag[17] == '+' && n > 18))) {
        if (n == 17) {
            snprintf(out, cap, "%.4s-%.2s-%.2s %.2s:%.2s", tag + 4, tag + 8, tag + 10,
                     tag + 13, tag + 15);
        } else {
            snprintf(out, cap, "%.4s-%.2s-%.2s %.2s:%.2s (%s)", tag + 4, tag + 8, tag + 10,
                     tag + 13, tag + 15, tag + 18);
        }
    } else {
        snprintf(out, cap, "%s", tag[0] ? tag : "unknown");
    }
}

static void rebuild(void);

/* The running build's tag. The image itself only knows its build time, so after
 * a Wi-Fi install the boot report keeps the server's tag (with the build name)
 * under SWU_RUNNING_KEY, and it is used while that build is still running. */
static bool running_tag(char tag[33], char elf[13]) {
    if (!mos_update_running_build(tag, elf)) return false;
    char saved[64] = {0};
    if (mos_svc_settings_get(SWU_RUNNING_KEY, saved, sizeof(saved)) && strlen(saved) > 13 &&
        strncmp(saved, elf, 12) == 0 && saved[12] == ' ') {
        snprintf(tag, 33, "%.32s", saved + 13);
    }
    return true;
}

static lv_obj_t* text(lv_obj_t* parent, const char* s, const lv_font_t* font, int32_t y) {
    lv_obj_t* l = mos_label(parent, s, font);
    lv_obj_set_pos(l, MOS_MARGIN, y);
    lv_obj_set_width(l, panel_w() - 2 * MOS_MARGIN);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    return l;
}

static lv_obj_t* button(lv_obj_t* parent, const char* label, int32_t x, int32_t y, int32_t w,
                        bool primary, lv_event_cb_t cb) {
    lv_obj_t* b = mos_obj(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, 80);
    mos_card_style(b, MOS_TILE_R, 2);
    if (primary) lv_obj_set_style_bg_color(b, lv_color_black(), 0);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* l = mos_label(b, label, mos_font_body());
    if (primary) lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);
    return b;
}

/* ------------------------------------------------------------- actions */

static void done_cb(lv_event_t* e) {
    (void)e;
    mos_swupdate_close();
}

static void check_cb(lv_event_t* e) {
    (void)e;
    if (mos_update_ui_check_now()) s_checking = true;
    rebuild();
}

static void install_cb(lv_event_t* e) {
    (void)e;
    s_view = SWU_CONFIRM;
    rebuild();
}

static void cancel_cb(lv_event_t* e) {
    (void)e;
    s_view = SWU_OVERVIEW;
    rebuild();
}

static void confirm_cb(lv_event_t* e) {
    (void)e;
    mos_update_status_t up;
    mos_update_status(&up);
    if (!up.firmware_ready || mos_firmware_busy()) {
        s_view = SWU_OVERVIEW;
        rebuild();
        return;
    }
    /* Remember the target first: the next boot reports success or failure. */
    char target[64];
    snprintf(target, sizeof(target), "%.12s %s", up.firmware_file + 9, up.firmware_tag);
    mos_svc_settings_set(SWU_TARGET_KEY, target);
    /* A rollback brings this build back; keep its name for "This device". */
    char running[64] = {0};
    if (!mos_svc_settings_get(SWU_RUNNING_KEY, running, sizeof(running))) running[0] = '\0';
    mos_svc_settings_set(SWU_PREVIOUS_KEY, running);
    if (!mos_firmware_role_start(MOS_FIRMWARE_ROLE_READER, MOS_FIRMWARE_UPDATE_HOST,
                                 up.firmware_file)) {
        mos_svc_settings_set(SWU_TARGET_KEY, "");
        snprintf(s_fail_text, sizeof(s_fail_text),
                 "The update could not start. Close any app and stop Transfer, then try again.");
        s_view = SWU_FAILED;
        rebuild();
        return;
    }
    ESP_LOGI(TAG, "install start file=%s tag=%s", up.firmware_file, up.firmware_tag);
    s_started = true;
    s_shown_percent = -1;
    s_view = SWU_PROGRESS;
    rebuild();
}

/* ------------------------------------------------------------- views */

static void build_overview(void) {
    const int32_t w = panel_w();
    lv_obj_t* title = mos_label(s_page, "Software update", mos_font_title());
    lv_obj_set_pos(title, MOS_MARGIN, 32);
    lv_obj_t* done = mos_obj(s_page);
    lv_obj_set_pos(done, w - MOS_MARGIN - 138, 20);
    lv_obj_set_size(done, 138, 68);
    mos_card_style(done, MOS_TILE_R, 2);
    lv_obj_add_flag(done, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(done, done_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_center(mos_label(done, "Done", mos_font_body()));

    char tag[33], elf[13], pretty[48], line[160];
    running_tag(tag, elf);
    pretty_tag(tag, pretty, sizeof(pretty));
    text(s_page, "This device", mos_font_caption(), 130);
    snprintf(line, sizeof(line), "mOS %s", pretty);
    text(s_page, line, mos_font_body(), 162);

    mos_update_status_t up;
    mos_update_status(&up);
    text(s_page, "Available", mos_font_caption(), 240);
    if (up.busy || s_checking) {
        text(s_page, "Checking for updates...", mos_font_body(), 272);
    } else if (up.firmware_ready) {
        pretty_tag(up.firmware_tag, pretty, sizeof(pretty));
        snprintf(line, sizeof(line), "mOS %s is ready to install.", pretty);
        text(s_page, line, mos_font_body(), 272);
    } else if (up.finished && up.failed) {
        text(s_page, up.message, mos_font_body(), 272);
    } else if (up.finished) {
        text(s_page, "mOS is up to date.", mos_font_body(), 272);
    } else {
        text(s_page, "Not checked yet.", mos_font_body(), 272);
    }

    const int32_t bw = w - 2 * MOS_MARGIN;
    int32_t y = 380;
    if (up.firmware_ready && !up.busy && !s_checking) {
        button(s_page, "Install update", MOS_MARGIN, y, bw, true, install_cb);
        y += 100;
    }
    if (!up.busy && !s_checking) button(s_page, "Check for updates", MOS_MARGIN, y, bw, false, check_cb);

    text(s_page,
         "Updates come over Wi-Fi from the update server on your PC. Installing takes about "
         "3 minutes. The device restarts twice and the screen pauses for about 2 minutes "
         "while the new mOS is written.",
         mos_font_caption(), y + 120);
}

static void build_confirm(void) {
    mos_update_status_t up;
    mos_update_status(&up);
    char pretty[48], line[200];
    pretty_tag(up.firmware_tag, pretty, sizeof(pretty));
    lv_obj_t* title = mos_label(s_page, "Install mOS update?", mos_font_title());
    lv_obj_set_pos(title, MOS_MARGIN, 32);
    snprintf(line, sizeof(line), "mOS %s will replace the version on this device.", pretty);
    text(s_page, line, mos_font_body(), 130);
    text(s_page,
         "Keep the device on and charged. It restarts, the screen stays still for about "
         "2 minutes while the update is written, then mOS starts by itself. Your apps, "
         "books and settings stay.",
         mos_font_body(), 230);
    const int32_t bw = (panel_w() - 2 * MOS_MARGIN - 16) / 2;
    button(s_page, "Cancel", MOS_MARGIN, 520, bw, false, cancel_cb);
    button(s_page, "Install now", MOS_MARGIN + bw + 16, 520, bw, true, confirm_cb);
}

static void build_progress(void) {
    const int32_t w = panel_w();
    lv_obj_t* title = mos_label(s_page, "Updating mOS", mos_font_title());
    lv_obj_set_pos(title, MOS_MARGIN, 120);
    text(s_page, "Do not turn off the device.", mos_font_body(), 200);

    s_bar = lv_bar_create(s_page);
    lv_obj_set_pos(s_bar, MOS_MARGIN, 300);
    lv_obj_set_size(s_bar, w - 2 * MOS_MARGIN, 36);
    lv_bar_set_range(s_bar, 0, 100);
    lv_obj_set_style_bg_color(s_bar, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_bar, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_bar, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, lv_color_black(), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar, 6, LV_PART_INDICATOR);
    lv_obj_set_style_anim_duration(s_bar, 0, 0);

    s_percent = text(s_page, "0%", mos_font_body(), 352);
    s_stage = text(s_page, "Preparing", mos_font_body(), 400);
    text(s_page,
         "Step 1 of 2: checking the update and saving a copy on the SD card.\n\n"
         "Step 2 of 2: the device restarts and writes the new mOS. The screen will not "
         "change for about 2 minutes. mOS then starts by itself.",
         mos_font_caption(), 500);
}

static void build_handoff(void) {
    lv_obj_t* title = mos_label(s_page, "Installing mOS", mos_font_title());
    lv_obj_set_pos(title, MOS_MARGIN, 200);
    text(s_page, "Do not turn off the device.", mos_font_body(), 290);
    text(s_page,
         "The screen will not change for about 2 minutes while the new mOS is written.\n\n"
         "The device restarts by itself when it is done. If this screen is still here "
         "after 5 minutes, connect the device to the PC.",
         mos_font_body(), 380);
}

static void build_failed(void) {
    lv_obj_t* title = mos_label(s_page, "Update not installed", mos_font_title());
    lv_obj_set_pos(title, MOS_MARGIN, 32);
    text(s_page, s_fail_text, mos_font_body(), 130);
    text(s_page, "The current mOS is unchanged.", mos_font_body(), 300);
    button(s_page, "Back", MOS_MARGIN, 420, panel_w() - 2 * MOS_MARGIN, false, cancel_cb);
}

static void rebuild(void) {
    if (!s_page) return;
    lv_obj_clean(s_page);
    s_bar = s_stage = s_percent = NULL;
    switch (s_view) {
        case SWU_OVERVIEW: build_overview(); break;
        case SWU_CONFIRM: build_confirm(); break;
        case SWU_PROGRESS: build_progress(); break;
        case SWU_HANDOFF: build_handoff(); break;
        case SWU_FAILED: build_failed(); break;
    }
    /* The hand-off screen must be crisp: it stays up for minutes. */
    if (s_view == SWU_HANDOFF) {
        mos_display_request_full();
    } else {
        mos_display_request_transition();
    }
}

/* ------------------------------------------------------------- polling */

static void poll_cb(lv_timer_t* t) {
    (void)t;
    if (!s_page) return;
    if (s_checking && !mos_update_ui_busy()) {
        s_checking = false;
        if (s_view == SWU_OVERVIEW) rebuild();
        return;
    }
    if (s_view != SWU_PROGRESS) return;
    mos_firmware_status_t st;
    mos_firmware_status(&st);
    if (st.busy && strcmp(st.stage, MOS_FIRMWARE_STAGE_HANDOFF) == 0) {
        ESP_LOGI(TAG, "hand-off screen");
        s_view = SWU_HANDOFF;
        rebuild();
        return;
    }
    if (!st.busy && s_started) {
        /* The worker returned without restarting: it failed. */
        s_started = false;
        mos_svc_settings_set(SWU_TARGET_KEY, "");
        snprintf(s_fail_text, sizeof(s_fail_text), "%s",
                 st.message[0] ? st.message : "The update stopped before it could install.");
        ESP_LOGW(TAG, "install failed: %s", s_fail_text);
        s_view = SWU_FAILED;
        rebuild();
        return;
    }
    if (!s_bar) return;
    const int pct = st.percent;
    if (s_shown_percent >= 0 && pct < s_shown_percent + SWU_REDRAW_STEP) return;
    s_shown_percent = pct;
    lv_bar_set_value(s_bar, pct, LV_ANIM_OFF);
    char p[16];
    snprintf(p, sizeof(p), "%d%%", pct);
    lv_label_set_text(s_percent, p);
    lv_label_set_text(s_stage, st.stage[0] ? st.stage : "Preparing");
}

/* ------------------------------------------------------------- public */

void mos_swupdate_open(void) {
    if (s_page) return;
    const int32_t w = panel_w();
    const int32_t h = panel_h();
    s_page = mos_obj(mos_ui_screen());
    lv_obj_set_pos(s_page, 0, MOS_SB_H);
    lv_obj_set_size(s_page, w, h - MOS_SB_H);
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(s_page, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_page, LV_OPA_COVER, 0);
    mos_firmware_status_t st;
    mos_firmware_status(&st);
    s_view = st.busy && s_started ? SWU_PROGRESS : SWU_OVERVIEW;
    s_checking = mos_update_ui_busy();
    rebuild();
    if (!s_poll) s_poll = lv_timer_create(poll_cb, SWU_POLL_MS, NULL);
    ESP_LOGI(TAG, "open");
}

bool mos_swupdate_close(void) {
    if (!s_page) return false;
    /* Installing: the page stays, so the hand-off screen can be drawn. */
    if (s_view == SWU_PROGRESS || s_view == SWU_HANDOFF) return true;
    lv_obj_delete(s_page);
    s_page = NULL;
    s_bar = s_stage = s_percent = NULL;
    if (s_poll) {
        lv_timer_delete(s_poll);
        s_poll = NULL;
    }
    mos_display_request_transition();
    return true;
}

bool mos_swupdate_visible(void) { return s_page != NULL; }

/* After a restart: did the last install land? Called once the shell is ready. */
void mos_swupdate_boot_report(void) {
    if (mos_firmware_take_rollback_notice()) {
        mos_svc_settings_set(SWU_TARGET_KEY, "");
        char previous[64] = {0};
        if (mos_svc_settings_get(SWU_PREVIOUS_KEY, previous, sizeof(previous)) && previous[0])
            mos_svc_settings_set(SWU_RUNNING_KEY, previous); /* running_tag() checks its elf */
        char tag[33], elf[13], pretty[48], msg[160];
        if (!running_tag(tag, elf)) return;
        pretty_tag(tag, pretty, sizeof(pretty));
        snprintf(msg, sizeof(msg), "The new mOS kept restarting, so mOS %s was put back.", pretty);
        ESP_LOGW(TAG, "boot report: %s", msg);
        mos_ui_toast(msg);
        return;
    }
    char target[64] = {0};
    if (!mos_svc_settings_get(SWU_TARGET_KEY, target, sizeof(target)) || target[0] == '\0') return;
    mos_svc_settings_set(SWU_TARGET_KEY, "");
    char tag[33], elf[13], pretty[48], msg[128];
    if (!running_tag(tag, elf)) return;
    const char* want_tag = strlen(target) > 13 ? target + 13 : "";
    if (strncmp(target, elf, 12) == 0) {
        mos_svc_settings_set(SWU_RUNNING_KEY, target);
        pretty_tag(want_tag, pretty, sizeof(pretty));
        snprintf(msg, sizeof(msg), "mOS updated to %s.", pretty);
    } else {
        pretty_tag(tag, pretty, sizeof(pretty));
        snprintf(msg, sizeof(msg), "The mOS update did not finish. mOS %s is still installed.",
                 pretty);
    }
    ESP_LOGI(TAG, "boot report: %s", msg);
    mos_ui_toast(msg);
}
