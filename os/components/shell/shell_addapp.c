/* Add app picker: packages from metalio/e-ink/catalog on the SD card.
 *
 * Check for updates asks the PC update server (tools/update-server.py, via
 * shell_update.c) to refresh that folder over Wi-Fi; Update all then installs
 * every installed app whose catalog version differs, one after another.
 *
 * The Home "+ Add app" tile opens this page. Installation runs through the
 * runtime's asynchronous install API (inflate needs a large PSRAM stack), so
 * this page only polls status and refreshes rows. Closing the page returns to
 * Home; an active install keeps polling until completion so Home refreshes. */
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "mos_firmware.h"
#include "mos_runtime.h"
#include "shell_internal.h"
#include "mos_placement.h"

static const char* TAG = "mos.addapp";

#define ADDAPP_ROW_H     136
#define ADDAPP_ROW_PITCH 148
#define ADDAPP_LIST_TOP  300
#define ADDAPP_BTN_Y     206
#define ADDAPP_BTN_H     68
#define ADDAPP_POLL_MS   250

static lv_obj_t* s_page;
static lv_obj_t* s_rows;
static lv_obj_t* s_status;
static lv_timer_t* s_poll;
static MOS_PSRAM_BSS mos_catalog_item_t s_items[MOS_CATALOG_MAX];
static int s_count;
static bool s_catalog_loading;
static bool s_install_active;
static char s_install_id[48];
static char s_install_name[64];
static char s_status_text[192];
static lv_obj_t* s_btn_check;
static lv_obj_t* s_btn_check_label;
static lv_obj_t* s_btn_all;
static bool s_update_all;   /* Update all is working through the list */
static int s_updated_count; /* apps Update all has installed so far */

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

static bool needs_action(const mos_catalog_item_t* item) {
    return !item->installed ||
           strcmp(item->version, item->installed_version) != 0;
}

static const char* action_text(const mos_catalog_item_t* item, bool installing,
                               bool* actionable) {
    *actionable = false;
    if (installing) return "Installing...";
    if (!needs_action(item)) return "Installed";
    if (s_install_active || s_update_all || mos_update_ui_busy())
        return item->installed ? "Update" : "Install";
    *actionable = true;
    return item->installed ? "Update" : "Install";
}

static void status_text_apply(void) {
    if (!s_status) return;
    if (s_status_text[0]) {
        lv_label_set_text(s_status, s_status_text);
    } else if (s_catalog_loading) {
        lv_label_set_text(s_status, "Loading packages...");
    } else if (s_count == 0) {
        lv_label_set_text(s_status,
                          "No packages found. Copy .mospkg files to "
                          "/metalio/e-ink/catalog on the SD card.");
    } else {
        lv_label_set_text(s_status, "Choose an app to install.");
    }
}

static void refresh_async(void* arg);

/* Keep a row description to two caption lines and never cut inside a UTF-8
 * code point. */
static void clamp_text(char* text, size_t cap, size_t max_bytes) {
    const size_t len = strlen(text);
    if (len <= max_bytes || max_bytes + 4 > cap) return;
    size_t cut = max_bytes;
    while (cut > 0 && ((unsigned char)text[cut] & 0xC0) == 0x80) --cut;
    memcpy(text + cut, "...", 4);
}

static bool update_pending(const mos_catalog_item_t* item) {
    return item->installed && strcmp(item->version, item->installed_version) != 0;
}

static int pending_updates(void) {
    int n = 0;
    for (int i = 0; i < s_count; ++i) n += update_pending(&s_items[i]) ? 1 : 0;
    return n;
}

static void buttons_apply(void) {
    if (!s_btn_check || !s_btn_all) return;
    const bool checking = mos_update_ui_busy();
    lv_label_set_text(s_btn_check_label, checking ? "Checking..." : "Check for updates");
    const bool show_all = !checking && !s_install_active && !s_catalog_loading &&
                          pending_updates() > 0;
    if (show_all) {
        lv_obj_clear_flag(s_btn_all, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_btn_all, LV_OBJ_FLAG_HIDDEN);
    }
}

static bool start_install(const mos_catalog_item_t* item) {
    if (mos_firmware_busy()) {
        snprintf(s_status_text, sizeof(s_status_text),
                 "Wait for the firmware operation to finish.");
        status_text_apply();
        mos_display_request_transition();
        return false;
    }
    if (!mos_app_install_start(item->path)) {
        snprintf(s_status_text, sizeof(s_status_text),
                 "Could not start installing %s. Try again.", item->name);
        status_text_apply();
        mos_display_request_transition();
        return false;
    }
    s_install_active = true;
    snprintf(s_install_id, sizeof(s_install_id), "%s", item->id);
    snprintf(s_install_name, sizeof(s_install_name), "%s", item->name);
    snprintf(s_status_text, sizeof(s_status_text), "Installing %s...", item->name);
    ESP_LOGI(TAG, "install start app=%s path=%s", item->id, item->path);
    if (s_poll) lv_timer_set_period(s_poll, ADDAPP_POLL_MS);
    /* Rebuild after the click event returns; do not delete the clicked row
     * inside its own callback. */
    lv_async_call(refresh_async, NULL);
    return true;
}

static void action_cb(lv_event_t* e) {
    const int index = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_install_active || s_update_all || mos_update_ui_busy() || index < 0 ||
        index >= s_count)
        return;
    const mos_catalog_item_t* item = &s_items[index];
    bool actionable = false;
    action_text(item, false, &actionable);
    if (!actionable) return;
    start_install(item);
}

/* Update all: install the next installed app whose catalog copy differs. */
static void update_all_next(void) {
    for (int i = 0; i < s_count; ++i) {
        if (update_pending(&s_items[i])) {
            if (start_install(&s_items[i])) return;
            break;
        }
    }
    s_update_all = false;
    if (s_updated_count > 0) {
        snprintf(s_status_text, sizeof(s_status_text), "Updated %d app%s.", s_updated_count,
                 s_updated_count == 1 ? "" : "s");
    }
}

static void update_all_cb(lv_event_t* e) {
    (void)e;
    if (s_install_active || s_update_all || mos_update_ui_busy()) return;
    s_update_all = true;
    s_updated_count = 0;
    update_all_next();
    buttons_apply();
}

static void check_cb(lv_event_t* e) {
    (void)e;
    if (s_install_active || s_update_all || mos_update_ui_busy()) return;
    if (mos_update_ui_check_now()) {
        snprintf(s_status_text, sizeof(s_status_text), "Checking for updates over Wi-Fi...");
    } else {
        snprintf(s_status_text, sizeof(s_status_text), "Could not start the update check.");
    }
    status_text_apply();
    buttons_apply(); /* small redraw: not a screen change */
}

static void refresh_async(void* arg) {
    (void)arg;
    if (!s_page) return;
    status_text_apply();
    buttons_apply();
    const int32_t width = panel_w() - 2 * MOS_MARGIN;
    lv_obj_clean(s_rows); /* s_rows sizes its scroll range from the rows */
    for (int i = 0; i < s_count; ++i) {
        const mos_catalog_item_t* item = &s_items[i];
        const bool installing =
            s_install_active && strcmp(s_install_id, item->id) == 0;
        bool actionable = false;
        const char* action = action_text(item, installing, &actionable);

        lv_obj_t* row = mos_obj(s_rows);
        lv_obj_set_pos(row, MOS_MARGIN, i * ADDAPP_ROW_PITCH);
        lv_obj_set_size(row, width, ADDAPP_ROW_H);
        mos_card_style(row, MOS_CARD_R, 1);

        lv_obj_t* name = mos_label(row, item->name, mos_font_body());
        lv_obj_set_pos(name, 20, 12);
        lv_obj_set_width(name, width - 216);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);

        char meta[192];
        if (item->installed && strcmp(item->version, item->installed_version) != 0) {
            snprintf(meta, sizeof(meta), "v%s (installed v%s)%s%s", item->version,
                     item->installed_version, item->description[0] ? "  " : "",
                     item->description);
        } else if (item->description[0]) {
            snprintf(meta, sizeof(meta), "v%s  %s", item->version, item->description);
        } else {
            snprintf(meta, sizeof(meta), "Version %s", item->version);
        }
        clamp_text(meta, sizeof(meta), 66);
        lv_obj_t* detail = mos_label(row, meta, mos_font_caption());
        lv_obj_set_pos(detail, 20, 58);
        lv_obj_set_width(detail, width - 216);
        lv_label_set_long_mode(detail, LV_LABEL_LONG_MODE_WRAP);

        lv_obj_t* btn = mos_obj(row);
        lv_obj_set_pos(btn, width - 16 - 168, (ADDAPP_ROW_H - 60) / 2);
        lv_obj_set_size(btn, 168, 60);
        mos_card_style(btn, MOS_TILE_R, 1);
        if (actionable) {
            lv_obj_set_style_bg_color(btn, lv_color_black(), 0);
        }
        lv_obj_t* al = mos_label(btn, action, mos_font_caption());
        if (actionable) lv_obj_set_style_text_color(al, lv_color_white(), 0);
        lv_obj_center(al);

        if (actionable) {
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(row, action_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
            lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(btn, action_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
        }
    }
    if (s_count == 0 && !s_catalog_loading) {
        lv_obj_t* empty = mos_label(s_rows,
                                    "Copy .mospkg files to the catalog folder on the SD card, "
                                    "then reopen Add app.",
                                    mos_font_body());
        lv_obj_set_pos(empty, MOS_MARGIN, 0);
        lv_obj_set_width(empty, width);
        lv_label_set_long_mode(empty, LV_LABEL_LONG_MODE_WRAP);
    }
    mos_display_request_transition();
}

static void poll_cb(lv_timer_t* timer) {
    (void)timer;
    bool changed = false;
    if (s_catalog_loading) {
        mos_catalog_status_t cs;
        mos_catalog_scan_status(&cs);
        if (!cs.busy) {
            s_catalog_loading = false;
            s_count = cs.count;
            if (s_count < 0) s_count = 0;
            if (s_count > MOS_CATALOG_MAX) s_count = MOS_CATALOG_MAX;
            changed = true;
            ESP_LOGI(TAG, "catalog loaded: %d package(s)", s_count);
        }
    }
    if (s_install_active) {
        mos_app_install_status_t st;
        mos_app_install_status(&st);
        if (!st.busy) {
            const char* name = s_install_name[0] ? s_install_name : "the app";
            if (st.result == MOS_OK) {
                snprintf(s_status_text, sizeof(s_status_text), "Installed %s.", name);
                if (s_update_all) ++s_updated_count;
                for (int i = 0; i < s_count; ++i) {
                    if (strcmp(s_items[i].id, s_install_id) == 0) {
                        s_items[i].installed = true;
                        memcpy(s_items[i].installed_version, s_items[i].version,
                               sizeof(s_items[i].installed_version));
                        s_items[i].installed_version[
                            sizeof(s_items[i].installed_version) - 1] = '\0';
                        break;
                    }
                }
                mos_home_refresh();
            } else {
                snprintf(s_status_text, sizeof(s_status_text),
                         "Could not install %s. %s", name,
                         st.message[0] ? st.message : "Check the package.");
                s_update_all = false; /* stop at the first failure */
            }
            ESP_LOGI(TAG, "install done app=%s result=%d %s", s_install_id, st.result,
                     st.message);
            s_install_active = false;
            s_install_id[0] = '\0';
            s_install_name[0] = '\0';
            changed = true;
            if (s_update_all) update_all_next();
            if (!s_page) {
                mos_home_refresh();
                mos_display_request_transition();
                if (s_poll) {
                    lv_timer_delete(s_poll);
                    s_poll = NULL;
                }
            }
        }
    }
    if (changed && s_page) {
        status_text_apply();
        refresh_async(NULL);
    }
}

static void done_cb(lv_event_t* e) {
    (void)e;
    mos_addapp_close();
}

void mos_addapp_open(void) {
    if (s_page || mos_shell_overlay_captures_input() || mos_ui_dialog_active()) return;
    if (mos_shell_shade_visible()) mos_shell_shade_hide_now();
    const int32_t w = panel_w();
    const int32_t h = panel_h();

    s_page = mos_obj(mos_ui_screen());
    lv_obj_set_pos(s_page, 0, MOS_SB_H);
    lv_obj_set_size(s_page, w, h - MOS_SB_H);
    lv_obj_add_flag(s_page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(s_page, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_page, LV_OPA_COVER, 0);

    lv_obj_t* title = mos_label(s_page, "Add app", mos_font_title());
    lv_obj_set_pos(title, MOS_MARGIN, 32);

    lv_obj_t* done = mos_obj(s_page);
    lv_obj_set_pos(done, w - MOS_MARGIN - 138, 20);
    lv_obj_set_size(done, 138, 68);
    mos_card_style(done, MOS_TILE_R, 2);
    lv_obj_add_flag(done, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(done, done_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_center(mos_label(done, "Done", mos_font_body()));

    lv_obj_t* hint =
        mos_label(s_page, "From the SD catalog or your PC's update server.",
                  mos_font_caption());
    lv_label_set_long_mode(hint, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_pos(hint, MOS_MARGIN, 104);
    lv_obj_set_width(hint, w - 2 * MOS_MARGIN);

    s_status = mos_label(s_page, "", mos_font_caption());
    lv_obj_set_pos(s_status, MOS_MARGIN, 140);
    lv_obj_set_width(s_status, w - 2 * MOS_MARGIN);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_MODE_WRAP);

    const int32_t bw = (w - 2 * MOS_MARGIN - 16) / 2;
    s_btn_check = mos_obj(s_page);
    lv_obj_set_pos(s_btn_check, MOS_MARGIN, ADDAPP_BTN_Y);
    lv_obj_set_size(s_btn_check, bw, ADDAPP_BTN_H);
    mos_card_style(s_btn_check, MOS_TILE_R, 2);
    lv_obj_add_flag(s_btn_check, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_btn_check, check_cb, LV_EVENT_CLICKED, NULL);
    s_btn_check_label = mos_label(s_btn_check, "Check for updates", mos_font_caption());
    lv_obj_center(s_btn_check_label);

    s_btn_all = mos_obj(s_page);
    lv_obj_set_pos(s_btn_all, MOS_MARGIN + bw + 16, ADDAPP_BTN_Y);
    lv_obj_set_size(s_btn_all, bw, ADDAPP_BTN_H);
    mos_card_style(s_btn_all, MOS_TILE_R, 2);
    lv_obj_set_style_bg_color(s_btn_all, lv_color_black(), 0);
    lv_obj_add_flag(s_btn_all, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_btn_all, update_all_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* all_label = mos_label(s_btn_all, "Update all", mos_font_caption());
    lv_obj_set_style_text_color(all_label, lv_color_white(), 0);
    lv_obj_center(all_label);
    lv_obj_add_flag(s_btn_all, LV_OBJ_FLAG_HIDDEN);

    /* Only the list scrolls; the title, Done and update buttons stay put.
     * No elastic overscroll or momentum: each extra frame is a panel update. */
    s_rows = mos_obj(s_page);
    lv_obj_set_pos(s_rows, 0, ADDAPP_LIST_TOP);
    lv_obj_set_size(s_rows, w, h - MOS_SB_H - ADDAPP_LIST_TOP);
    /* Clickable so a drag that starts on a plain row or a gap finds this
     * scroll area (LVGL only starts scrolling from a clickable object). */
    lv_obj_add_flag(s_rows, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_rows, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_rows, LV_DIR_VER);
    lv_obj_clear_flag(s_rows, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_clear_flag(s_rows, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_set_scrollbar_mode(s_rows, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_bottom(s_rows, 16, 0);

    s_catalog_loading = true;
    s_count = 0;
    if (s_install_active) {
        if (s_install_name[0]) {
            snprintf(s_status_text, sizeof(s_status_text), "Installing %s...",
                     s_install_name);
        }
    } else {
        s_status_text[0] = '\0';
    }
    if (!mos_catalog_scan_start(s_items, MOS_CATALOG_MAX)) {
        ESP_LOGW(TAG, "catalog scan did not start");
    }
    status_text_apply();
    refresh_async(NULL);
    if (!s_poll) {
        s_poll = lv_timer_create(poll_cb, ADDAPP_POLL_MS, NULL);
    }
    /* Pick up a scan that finished immediately (or on the preview stub). */
    poll_cb(NULL);
    ESP_LOGI(TAG, "open");
}

bool mos_addapp_close(void) {
    if (!s_page) return false;
    lv_obj_delete(s_page);
    s_page = NULL;
    s_rows = NULL;
    s_status = NULL;
    s_btn_check = NULL;
    s_btn_check_label = NULL;
    s_btn_all = NULL;
    s_catalog_loading = false;
    if (!s_install_active && s_poll) {
        lv_timer_delete(s_poll);
        s_poll = NULL;
    }
    mos_home_refresh();
    mos_display_request_transition();
    return true;
}

bool mos_addapp_visible(void) { return s_page != NULL; }

void mos_addapp_update_done(void) {
    if (!s_page) return;
    mos_update_status_t st;
    mos_update_status(&st);
    snprintf(s_status_text, sizeof(s_status_text), "%s", st.message);
    if (st.downloaded == 0) {
        /* Nothing new on the card: only the status line and buttons change.
         * A rebuild here counted as a screen change and flashed the panel. */
        status_text_apply();
        buttons_apply();
        return;
    }
    /* The catalog folder changed: read it again. */
    if (!s_install_active) {
        s_count = 0; /* the scan rewrites s_items on its own task */
        s_catalog_loading = mos_catalog_scan_start(s_items, MOS_CATALOG_MAX);
    }
    status_text_apply();
    refresh_async(NULL);
}
