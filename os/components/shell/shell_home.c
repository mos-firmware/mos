/*
 * Mos shell — home screen (docs/DESIGN.md).
 *
 * Grammar: 4-column app grid with labels, page dots, a pinned row of bare
 * icons that never move, and a quiet status line. Ink on paper: white field,
 * black glyphs, 1 px hairlines, radius 6 tiles / 10 cards. No squircles, no
 * dock strip, no shadows.
 *
 * Three layout variants, chosen at runtime from the setting
 * "display.home_variant" (Settings > Home layout); MOS_HOME_VARIANT only seeds
 * the first run. All three are always compiled in:
 *   0 / A  pure grid + status line              (default: the phone home)
 *   1 / B  grid + a "continue reading" card
 *   2 / C  grid + a recent-apps row above the pinned row
 *
 * With no packages installed the grid is not an apology: it shows one
 * "Install apps" tile, Settings, and a single line explaining where packages
 * go. No large empty card.
 */
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "mos_runtime.h"
#include "mos_services.h"
#include "mos_firmware.h"
#include "shell_internal.h"
#include "shell_firmware_items.h"
#include "mos_placement.h"

static const char* TAG = "mos_shell";

#define MAX_ITEMS (MOS_MAX_APPS + 5) /* apps + Settings + "Install apps" */
#define MAX_PAGES 8
#define MAX_FW 2

/* Firmware band: the resident reader/writer firmwares sit above the apps as
 * wide cards, then a heavy rule. Opening one restarts the device into another
 * firmware, so it never looks like an app tile and never pages away. Absent
 * (zero height) when no firmware is installed. Absolute y like MOS_GRID_TOP. */
#define FW_BAND_TOP (MOS_SB_H + 16)
#define FW_CARD_H   104
#define FW_CARD_GAP 16
#define FW_RULE_GAP 16
#define FW_RULE_H   3
#define FW_BAND_H   (FW_CARD_H + FW_RULE_GAP + FW_RULE_H)

#if MOS_HOME_VARIANT < 0 || MOS_HOME_VARIANT >= MOS_HOME_VARIANT_COUNT
#error "MOS_HOME_VARIANT must be 0, 1 or 2"
#endif

typedef enum {
    ITEM_APP = 0,
    ITEM_SETTINGS,
    ITEM_INSTALL, /* empty state: the one obvious action */
    ITEM_FIRMWARE,
    ITEM_ADD,     /* "+ Add app" package picker */
} item_kind_t;

typedef struct {
    item_kind_t kind;
    char id[48];
    char name[64];
    char firmware_id[24];
    uint8_t role; /* ITEM_FIRMWARE: 0 reader, 1 writer */
} item_t;

static lv_obj_t* s_home;
static lv_obj_t* s_grid;
static lv_obj_t* s_dots;
static lv_obj_t* s_pinned;
static lv_obj_t* s_recent;
static lv_obj_t* s_band;
static mos_reading_card_t s_card;

static MOS_PSRAM_BSS item_t s_items[MAX_ITEMS];
static int s_item_count;
static int s_app_count;
static item_t s_fw[MAX_FW];
static int s_fw_count;
static bool s_band_on; /* the layout was built with the firmware band */
static int s_page;
static int s_per_page = 20;
static int s_variant = MOS_HOME_VARIANT; /* resolved from the setting in mos_home_build */
static uint32_t s_items_sig;  /* id + version + size of every app, this refresh */
static uint32_t s_icons_sig;  /* signature the icon cache was built for */
static bool s_firmware_opening;

static void build_page(void);
static void build_dots(void);
static void build_layout(void);

/* -------------------------------------------------------------- geometry -- */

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

static int32_t pinned_y(void) { return panel_h() - MOS_PINNED_GAP - MOS_PINNED_ICON; }
static int32_t dots_y(void) { return pinned_y() - 32; }

/* Everything under the status line moves down by this much when the band shows:
 * the band, then the usual gap between the status line and the first row. */
static int32_t band_shift(void) { return s_band_on ? FW_BAND_TOP + FW_BAND_H - MOS_SB_H : 0; }

static int32_t grid_top(void) {
    if (s_variant == 1) return MOS_GRID_TOP + band_shift() + MOS_READING_CARD_H + 20;
    return MOS_GRID_TOP + band_shift();
}

static int32_t grid_bottom(void) {
    if (s_variant == 2) return dots_y() - MOS_RECENT_H - 20;
    return dots_y() - 16;
}

static int rows_per_page(void) {
    int rows = (int)((grid_bottom() - grid_top()) / MOS_ROW_PITCH);
    if (rows < 1) rows = 1;
    if (rows > MOS_PER_PAGE_MAX / MOS_GRID_COLS) rows = MOS_PER_PAGE_MAX / MOS_GRID_COLS;
    return rows;
}

static int32_t cell_w(void) { return (panel_w() - 2 * MOS_MARGIN) / MOS_GRID_COLS; }

/* -------------------------------------------------------------- variant -- */

const char* mos_home_variant_name(int variant) {
    switch (variant) {
        case 0: return "Grid";
        case 2: return "Recent row";
        default: return "Reading card";
    }
}

int mos_home_variant(void) {
    /* W34: the phone home (pure grid) is the default. A value persisted before
     * this change (or left behind by layout testing) would otherwise keep the
     * reading card, so migrate once. The Settings row still changes it after. */
    if (mos_svc_settings_get_int("display.home_variant.default_v2", 0) == 0) {
        mos_svc_settings_set_int(MOS_HOME_VARIANT_KEY, MOS_HOME_VARIANT);
        mos_svc_settings_set_int("display.home_variant.default_v2", 1);
        ESP_LOGI(TAG, "home layout default -> %d (%s)", MOS_HOME_VARIANT,
                 mos_home_variant_name(MOS_HOME_VARIANT));
    }
    int32_t v = mos_svc_settings_get_int(MOS_HOME_VARIANT_KEY, MOS_HOME_VARIANT);
    if (v < 0 || v >= MOS_HOME_VARIANT_COUNT) v = MOS_HOME_VARIANT;
    return (int)v;
}

int mos_home_current_variant(void) { return s_variant; }

void mos_home_set_variant(int variant) {
    if (variant < 0 || variant >= MOS_HOME_VARIANT_COUNT) variant = MOS_HOME_VARIANT;
    mos_svc_settings_set_int(MOS_HOME_VARIANT_KEY, variant);
    ESP_LOGI(TAG, "home layout -> %d (%s)", variant, mos_home_variant_name(variant));
    if (variant == s_variant) return;
    s_variant = variant;
    s_page = 0;
    build_layout(); /* no-op before mos_home_build(); the setting is read there */
    mos_display_request_transition();
}

/* --------------------------------------------------------------- items --- */

static uint32_t sig_mix(uint32_t hash, const char* text) {
    for (const unsigned char* p = (const unsigned char*)text; *p; ++p) {
        hash = (hash ^ *p) * 16777619u;
    }
    return hash;
}

/* One card per installed, non-pending firmware role: reader, then writer. */
static uint32_t load_firmware(uint32_t sig) {
    s_fw_count = 0;
    for (int role = 0; role < mos_fwi_role_count() && s_fw_count < MAX_FW; ++role) {
        mos_firmware_status_t firmware;
        mos_fwi_status(role, &firmware);
        if (!mos_fwi_card_ready(&firmware)) continue;
        item_t* it = &s_fw[s_fw_count++];
        it->kind = ITEM_FIRMWARE;
        it->role = (uint8_t)role;
        mos_fwi_card_id(&firmware, it->id, sizeof(it->id));
        if (!it->id[0]) snprintf(it->id, sizeof(it->id), "firmware");
        snprintf(it->name, sizeof(it->name), "%s", firmware.name);
        snprintf(it->firmware_id, sizeof(it->firmware_id), "%s", firmware.id);
        sig = sig_mix(sig, firmware.id);
        sig = sig_mix(sig, firmware.version);
    }
    return sig;
}

static void load_items(void) {
    s_item_count = 0;
    s_app_count = 0;
    uint32_t sig = 2166136261u;
    /* The built-in Reader comes first: it is part of mOS, not an installed app. */
    if (s_item_count < MAX_ITEMS) {
        item_t* it = &s_items[s_item_count++];
        it->kind = ITEM_APP;
        snprintf(it->id, sizeof(it->id), "reader");
        snprintf(it->name, sizeof(it->name), "%s", MOS_READER_NAME);
        ++s_app_count;
    }
    /* Built-in Web browser (M4a). */
    if (s_item_count < MAX_ITEMS) {
        item_t* it = &s_items[s_item_count++];
        it->kind = ITEM_APP;
        snprintf(it->id, sizeof(it->id), "web");
        snprintf(it->name, sizeof(it->name), "%s", "Web");
        ++s_app_count;
    }
    int n = mos_app_count();
    if (n < 0) n = 0;
    for (int i = 0; i < n && s_item_count < MOS_MAX_APPS; ++i) {
        mos_app_info_t info;
        if (!mos_app_info(i, &info)) continue;
        if (!info.name[0]) continue;
        item_t* it = &s_items[s_item_count++];
        it->kind = ITEM_APP;
        snprintf(it->id, sizeof(it->id), "%s", info.id);
        snprintf(it->name, sizeof(it->name), "%s", info.name);
        s_app_count++;
        sig = sig_mix(sig, info.id);
        sig = sig_mix(sig, info.version);
        sig = (sig ^ info.size) * 16777619u;
    }
    sig = load_firmware(sig);
    if (s_item_count < MAX_ITEMS) {
        item_t* it = &s_items[s_item_count++];
        it->kind = ITEM_ADD;
        snprintf(it->id, sizeof(it->id), "addapp");
        snprintf(it->name, sizeof(it->name), "Add app");
    }
    s_items_sig = (sig ^ (uint32_t)s_item_count) * 16777619u;
    /* First run: one intentional action, not an empty screen. */
    if (s_app_count == 0) {
        item_t* it = &s_items[s_item_count++];
        it->kind = ITEM_INSTALL;
        snprintf(it->id, sizeof(it->id), "install");
        snprintf(it->name, sizeof(it->name), "Install apps");
    }
    if (s_item_count < MAX_ITEMS) {
        item_t* it = &s_items[s_item_count++];
        it->kind = ITEM_SETTINGS;
        snprintf(it->id, sizeof(it->id), "settings");
        snprintf(it->name, sizeof(it->name), "Settings");
    }
#ifndef MOS_MINIMAL
    const char* native_ids[] = {"camera"};
    const char* native_names[] = {"QR Scanner"};
    for (int i = 0; i < 1 && s_item_count < MAX_ITEMS; ++i) {
        item_t* it = &s_items[s_item_count++];
        it->kind = ITEM_APP;
        snprintf(it->id, sizeof(it->id), "%s", native_ids[i]);
        snprintf(it->name, sizeof(it->name), "%s", native_names[i]);
    }
#endif
    s_per_page = rows_per_page() * MOS_GRID_COLS;
    if (s_per_page < 1) s_per_page = 1;
}

static int page_count(void) {
    int pages = (s_item_count + s_per_page - 1) / s_per_page;
    if (pages < 1) pages = 1;
    if (pages > MAX_PAGES) pages = MAX_PAGES;
    return pages;
}

static void show_install_hint(void) {
    mos_ui_dialog("Install apps",
                  "Copy .mospkg packages to the SD card under /metalio/e-ink/apps, then restart Mos. "
                  "Settings is built in.",
                  false, NULL, NULL);
}

static void open_item(const item_t* it) {
    if (!it) return;
    if (it->kind == ITEM_SETTINGS) {
        mos_shell_show_settings();
    } else if (it->kind == ITEM_INSTALL) {
        show_install_hint();
    } else if (it->kind == ITEM_ADD) {
        mos_addapp_open();
    } else if (it->kind == ITEM_FIRMWARE) {
        if (s_firmware_opening) return;
        mos_firmware_status_t st;
        mos_fwi_status(it->role, &st);
        if (st.busy) {
            mos_ui_toast("Wait for the firmware operation to finish.");
            return;
        }
        if (!st.enabled || !st.installed || st.pending) {
            mos_ui_toast("Firmware not ready. Check Settings > Firmwares.");
            return;
        }
        if (!mos_firmware_role_start(it->role ? MOS_FIRMWARE_ROLE_WRITER : MOS_FIRMWARE_ROLE_READER,
                                     MOS_FIRMWARE_LAUNCH, NULL)) {
            mos_fwi_status(it->role, &st);
            mos_ui_toast(st.busy ? "Wait for the firmware operation to finish." :
                         st.message[0] ? st.message : "Could not open firmware.");
            return;
        }
        s_firmware_opening = true;
        char text[96];
        snprintf(text, sizeof(text), "Opening %s...", it->name);
        mos_ui_toast_hold(text);
    } else {
        mos_shell_open_app(it->id);
    }
}

/* The shared service poll also observes very fast failures where busy never
 * reaches a UI timer tick. Successful launches restart before reaching idle. */
void mos_home_firmware_result(bool busy, const char* message) {
    if (!s_firmware_opening || busy) return;
    s_firmware_opening = false;
    mos_ui_toast_release();
    mos_ui_toast(message && message[0] ? message : "Could not open firmware.");
}

/* --------------------------------------------------------------- tiles --- */

static const char* item_glyph(const item_t* it) {
    if (!it) return NULL;
    if (it->kind == ITEM_SETTINGS) return "\xef\x80\x93";  /* U+F013 gear */
    if (it->kind == ITEM_INSTALL) return "\xef\x80\x99";   /* U+F019 download */
    return mos_icon_glyph(it->id, it->name);
}

/* Packaged artwork. Native 1:1 (LVGL's software transform does not handle I1
 * sources, and the pack target is exactly the 80 px tile), so the hairline is a
 * separate frame over the image instead of the tile border. */
static bool tile_art(lv_obj_t* tile, const item_t* it, int32_t box) {
    if (!it || (it->kind != ITEM_APP && it->kind != ITEM_FIRMWARE)) return false;
    const lv_image_dsc_t* dsc = it->kind == ITEM_FIRMWARE ?
        mos_icon_for_firmware(it->firmware_id) : mos_icon_for_app(it->id);
    if (!dsc) return false;

    mos_card_style(tile, MOS_TILE_R, 0);
    lv_obj_t* img = lv_image_create(tile);
    lv_obj_remove_style_all(img);
    lv_image_set_src(img, dsc);
    lv_obj_center(img);

    lv_obj_t* frame = mos_obj(tile);
    lv_obj_set_pos(frame, 0, 0);
    lv_obj_set_size(frame, box, box);
    lv_obj_set_style_radius(frame, MOS_TILE_R, 0);
    lv_obj_set_style_border_width(frame, 1, 0);
    lv_obj_set_style_border_color(frame, lv_color_black(), 0);
    lv_obj_set_style_border_opa(frame, LV_OPA_COVER, 0);
    return true;
}

/* Returns true when the tile holds artwork; otherwise the caller applies the
 * regular tile style (the glyph does not need one). */
static bool fill_tile(lv_obj_t* tile, const item_t* it, int32_t box) {
    if (tile_art(tile, it, box)) return true;
    if (it && it->kind == ITEM_ADD) {
        /* Plus drawn with two bars: crisp at 1 bit and independent of fonts. */
        const int32_t length = box * 45 / 100;
        const int32_t thick = 4;
        lv_obj_t* h = mos_obj(tile);
        lv_obj_set_pos(h, (box - length) / 2, (box - thick) / 2);
        lv_obj_set_size(h, length, thick);
        lv_obj_set_style_bg_color(h, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(h, LV_OPA_COVER, 0);
        lv_obj_t* v = mos_obj(tile);
        lv_obj_set_pos(v, (box - thick) / 2, (box - length) / 2);
        lv_obj_set_size(v, thick, length);
        lv_obj_set_style_bg_color(v, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(v, LV_OPA_COVER, 0);
        return false;
    }

    const char* glyph = item_glyph(it);
    if (glyph) {
        lv_obj_t* label = mos_label(tile, glyph, mos_font_icon());
        lv_obj_set_style_text_color(label, lv_color_black(), 0);
        lv_obj_center(label);
    } else {
        char initial[2] = {(char)(it->name[0] ? it->name[0] : '?'), '\0'};
        if (initial[0] >= 'a' && initial[0] <= 'z') initial[0] = (char)(initial[0] - 'a' + 'A');
        lv_obj_t* label = mos_label(tile, initial, mos_font_title());
        lv_obj_center(label);
    }
    return false;
}

static void item_click_cb(lv_event_t* e) { open_item((const item_t*)lv_event_get_user_data(e)); }

/* One app: hairline tile with a thin glyph, optional 28 px label under it. */
static lv_obj_t* app_cell(lv_obj_t* parent, const item_t* it, int32_t x, int32_t y, int32_t w, int32_t icon,
                          bool with_label) {
    lv_obj_t* cell = mos_obj(parent);
    lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(cell, x, y);
    const int32_t label_h = with_label ? 8 + MOS_LABEL_H : 0;
    lv_obj_set_size(cell, w, icon + label_h);

    lv_obj_t* tile = mos_obj(cell);
    lv_obj_set_pos(tile, (w - icon) / 2, 0);
    lv_obj_set_size(tile, icon, icon);
    if (!fill_tile(tile, it, icon)) mos_tile_style(tile, MOS_TILE_R, 1);

    if (with_label) {
        /* Caption size keeps a real gutter between two long names ("Flashcards"
         * next to "Dictionary") at four columns; body 28 collides at 684 px. */
        lv_obj_t* l = mos_label(cell, it->name, mos_font_caption());
        lv_obj_set_pos(l, 0, icon + 8);
        lv_obj_set_width(l, w);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    }
    lv_obj_add_event_cb(cell, item_click_cb, LV_EVENT_CLICKED, (void*)it);
    return cell;
}

/* ---------------------------------------------------------------- grid --- */

static void build_page(void) {
    if (!s_grid) return;
    lv_obj_clean(s_grid);
    const int32_t w = cell_w();
    const int32_t top = grid_top() - MOS_SB_H;
    const int start = s_page * s_per_page;
    const int cols = MOS_GRID_COLS;

    for (int i = 0; i < s_per_page; ++i) {
        const int index = start + i;
        if (index >= s_item_count) break;
        app_cell(s_grid, &s_items[index], MOS_MARGIN + (i % cols) * w, top + (i / cols) * MOS_ROW_PITCH, w,
                 MOS_ICON_SZ, true);
    }
}

/* ------------------------------------------------------- firmware band -- */

/* Wide card: brand art, name, role. Not a tile, so it cannot pass for an app. */
static void firmware_card(lv_obj_t* parent, const item_t* it, int32_t x, int32_t w) {
    lv_obj_t* card = mos_obj(parent);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(card, x, 0);
    lv_obj_set_size(card, w, FW_CARD_H);
    mos_card_style(card, MOS_CARD_R, 1);

    const int32_t pad = (FW_CARD_H - 2 - MOS_ICON_SZ) / 2;
    lv_obj_t* tile = mos_obj(card);
    lv_obj_set_pos(tile, pad, pad);
    lv_obj_set_size(tile, MOS_ICON_SZ, MOS_ICON_SZ);
    if (!fill_tile(tile, it, MOS_ICON_SZ)) mos_tile_style(tile, MOS_TILE_R, 1);

    const int32_t text_x = pad + MOS_ICON_SZ + 16;
    const int32_t text_w = w - 2 - text_x - pad;
    lv_obj_t* name = mos_label(card, it->name, mos_font_body());
    lv_obj_set_pos(name, text_x, pad + 4);
    lv_obj_set_size(name, text_w, lv_font_get_line_height(mos_font_body()));
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);

    /* "Writer firmware" fits a full-width card; a half card says "Writer". */
    const char* kind = mos_fwi_kind(it->role, it->firmware_id);
    const bool generic = !strcmp(kind, "Firmware");
    char role[24];
    snprintf(role, sizeof(role), "%s%s", kind, s_fw_count > 1 || generic ? "" : " firmware");
    lv_obj_t* caption = mos_label(card, role, mos_font_caption());
    lv_obj_set_pos(caption, text_x, pad + 46);
    lv_obj_set_size(caption, text_w, lv_font_get_line_height(mos_font_caption()));
    lv_label_set_long_mode(caption, LV_LABEL_LONG_MODE_DOTS);

    lv_obj_add_event_cb(card, item_click_cb, LV_EVENT_CLICKED, (void*)it);
}

static void build_band(void) {
    if (!s_band) return;
    lv_obj_clean(s_band);
    if (s_fw_count <= 0) return;
    const int32_t span = panel_w() - 2 * MOS_MARGIN;
    const int32_t w = (span - (s_fw_count - 1) * FW_CARD_GAP) / s_fw_count;
    for (int i = 0; i < s_fw_count; ++i) firmware_card(s_band, &s_fw[i], MOS_MARGIN + i * (w + FW_CARD_GAP), w);

    /* Heavier than the dock hairline: other firmwares above, mOS apps below. */
    lv_obj_t* rule = mos_obj(s_band);
    lv_obj_set_pos(rule, MOS_MARGIN, FW_CARD_H + FW_RULE_GAP);
    lv_obj_set_size(rule, span, FW_RULE_H);
    lv_obj_set_style_bg_color(rule, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
}

/* ---------------------------------------------------------------- dots --- */

static void dot_click_cb(lv_event_t* e) {
    int page = (int)(intptr_t)lv_event_get_user_data(e);
    const int pages = page_count();
    if (page < 0 || page >= pages) return;
    /* The current page's dot acts like a swipe left: on to the next page. */
    if (page == s_page) page = (page + 1) % pages;
    if (page == s_page) return;
    s_page = page;
    build_page();
    build_dots();
    mos_display_request_transition();
}

static void build_dots(void) {
    if (!s_dots) return;
    lv_obj_clean(s_dots);
    const int pages = page_count();
    if (pages <= 1) {
        lv_obj_add_flag(s_dots, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(s_dots, LV_OBJ_FLAG_HIDDEN);

    const int32_t d = 10, pitch = 22;
    const int32_t total = (pages - 1) * pitch + d;
    int32_t x = (panel_w() - total) / 2;
    for (int i = 0; i < pages; ++i) {
        lv_obj_t* dot = mos_obj(s_dots);
        lv_obj_set_pos(dot, x, 0);
        lv_obj_set_size(dot, d, d);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        if (i == s_page) {
            lv_obj_set_style_bg_color(dot, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        } else {
            lv_obj_set_style_border_width(dot, 1, 0);
            lv_obj_set_style_border_color(dot, lv_color_black(), 0);
        }
        lv_obj_add_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(dot, 12);
        lv_obj_add_event_cb(dot, dot_click_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
        x += pitch;
    }
}

void mos_home_refresh_dots(void) { build_dots(); }

/* -------------------------------------------------------- pinned row ----- */

static void build_pinned(void) {
    if (!s_pinned) return;
    lv_obj_clean(s_pinned);

    /* Empty first run: Settings is the only thing worth pinning. Otherwise the
     * dock mirrors the first four apps and never moves with the page. */
    int pick[MOS_DOCK_MAX];
    int count = 0;
    if (s_app_count == 0) {
        if (s_item_count > 0) pick[count++] = s_item_count - 1;
    } else {
        /* Saved dock order (home.pinned), else the first items. Firmwares live in
         * the band above the grid, never in the dock. */
        const char* ids[MAX_ITEMS];
        for (int i = 0; i < s_item_count; ++i) ids[i] = s_items[i].id;
        count = mos_dock_select(ids, s_item_count, pick);
    }
    if (count <= 0) return;
    const int32_t icon = MOS_PINNED_ICON;
    const int32_t pitch = icon + 32;
    const int32_t total = count * pitch - 32;
    int32_t x = (panel_w() - total) / 2;
    const int32_t y = (MOS_PINNED_ICON - icon) / 2;

    for (int i = 0; i < count; ++i) {
        app_cell(s_pinned, &s_items[pick[i]], x, y, icon, icon, false);
        x += pitch;
    }
}

/* ----------------------------------------- continue reading (shared) ------
 * One data source (reader.* settings written by the Reader app) and one card
 * implementation, used by home variant B and by the notifications shade.
 */

bool mos_shell_reading_state(char* title, size_t title_cap, char* chapter, size_t chapter_cap,
                             int32_t* percent) {
    if (!title || title_cap == 0 || !percent) return false;
    title[0] = '\0';
    *percent = 0;
    if (chapter && chapter_cap) chapter[0] = '\0';

    char buf[96];
    buf[0] = '\0';
    if (!mos_svc_settings_get("reader.title", buf, sizeof(buf)) || !buf[0]) return false;
    snprintf(title, title_cap, "%s", buf);

    *percent = mos_svc_settings_get_int("reader.percent", 0);
    if (*percent < 0) *percent = 0;
    if (*percent > 100) *percent = 100;
    if (chapter && chapter_cap) mos_svc_settings_get("reader.chapter", chapter, chapter_cap);
    return true;
}

static void card_click_cb(lv_event_t* e) {
    (void)e;
    if (mos_shell_shade_visible()) mos_shell_shade_hide_now();
    mos_shell_open_app("reader");
}

void mos_shell_reading_card_refresh(mos_reading_card_t* card) {
    if (!card || !card->title || !card->detail) return;

    char title[96] = "Continue reading";
    char chapter[48] = "";
    char detail[96] = "Nothing open yet \xe2\x80\xa2 start a book in " MOS_READER_NAME;
    int32_t percent = 0;
    const bool have = mos_shell_reading_state(title, sizeof(title), chapter, sizeof(chapter), &percent);
    if (have) {
        if (chapter[0]) {
            snprintf(detail, sizeof(detail), "%s  \xe2\x80\xa2  %d%% read", chapter, (int)percent);
        } else {
            snprintf(detail, sizeof(detail), "%d%% read", (int)percent);
        }
    }

    /* Only touch labels on change: the chrome timer calls this periodically and
     * e-ink should not repaint identical text. */
    if (strcmp(lv_label_get_text(card->title), title) != 0) lv_label_set_text(card->title, title);
    if (strcmp(lv_label_get_text(card->detail), detail) != 0) lv_label_set_text(card->detail, detail);

    if (card->fill) {
        if (have && percent > 0) {
            const int32_t track_w = card->width - 40;
            const int32_t fill_w = track_w * percent / 100;
            if (lv_obj_get_width(card->fill) != fill_w) lv_obj_set_width(card->fill, fill_w);
            lv_obj_clear_flag(card->fill, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(card->fill, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void mos_shell_reading_card_build(mos_reading_card_t* card, lv_obj_t* parent, int32_t x, int32_t y,
                                  int32_t width) {
    if (!card || !parent) return;
    memset(card, 0, sizeof(*card));
    card->width = width;

    card->card = mos_obj(parent);
    lv_obj_set_pos(card->card, x, y);
    lv_obj_set_size(card->card, width, MOS_READING_CARD_H);
    mos_card_style(card->card, MOS_CARD_R, 1);
    lv_obj_add_flag(card->card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card->card, card_click_cb, LV_EVENT_CLICKED, NULL);

    const lv_image_dsc_t* art = mos_shell_reader_card_art();
    int left = 20;
    if (art) {
        lv_obj_t* image = lv_image_create(card->card);
        lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE);
        lv_image_set_src(image, art);
        lv_obj_set_pos(image, 8, 7);
        left = 116;
        card->width -= left - 20;
    }
    lv_obj_t* caption = mos_label(card->card, "CONTINUE READING", mos_font_caption());
    lv_obj_set_pos(caption, left, 14);

    card->title = mos_label(card->card, "", mos_font_title());
    lv_obj_set_pos(card->title, left, 40);
    lv_obj_set_size(card->title, width - left - 20, 48);
    lv_label_set_long_mode(card->title, LV_LABEL_LONG_MODE_DOTS);

    card->detail = mos_label(card->card, "", mos_font_body());
    lv_obj_set_pos(card->detail, left, 88);
    lv_obj_set_size(card->detail, width - left - 20, 40);
    lv_label_set_long_mode(card->detail, LV_LABEL_LONG_MODE_DOTS);

    /* progress: 1 px track, 5 px ink fill (informative, not decoration) */
    lv_obj_t* track = mos_obj(card->card);
    lv_obj_set_pos(track, left, MOS_READING_CARD_H - 16);
    lv_obj_set_size(track, width - left - 20, 1);
    lv_obj_set_style_bg_color(track, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);

    card->fill = mos_obj(card->card);
    lv_obj_set_pos(card->fill, left, MOS_READING_CARD_H - 18);
    lv_obj_set_size(card->fill, 1, 5);
    lv_obj_set_style_bg_color(card->fill, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(card->fill, LV_OPA_COVER, 0);

    mos_shell_reading_card_refresh(card);
}

/* ---------------------------------------------- variant B: reading card -- */

static void build_card(void) {
    mos_shell_reading_card_build(&s_card, s_home, MOS_MARGIN, MOS_GRID_TOP + band_shift() - MOS_SB_H,
                                 panel_w() - 2 * MOS_MARGIN);
}

static void card_apply(void) { mos_shell_reading_card_refresh(&s_card); }

/* -------------------------------------------------- variant C: recent ---- */

static void build_recent(void) {
    if (!s_recent) return;
    lv_obj_clean(s_recent);

    char ids[4][48];
    const int n = mos_shell_recent_apps(ids, 4);

    lv_obj_t* caption = mos_label(s_recent, "RECENT", mos_font_caption());
    lv_obj_set_pos(caption, MOS_MARGIN, 0);

    if (n <= 0) {
        lv_obj_t* none = mos_label(s_recent, "Apps you open appear here.", mos_font_body());
        lv_obj_set_pos(none, MOS_MARGIN, 34);
        return;
    }

    /* find each id in the item list so names/icons stay consistent */
    const int32_t icon = MOS_ICON_SZ;
    int32_t x = MOS_MARGIN;
    for (int r = 0; r < n; ++r) {
        const item_t* found = NULL;
        for (int i = 0; i < s_item_count; ++i) {
            if (strcmp(s_items[i].id, ids[r]) == 0) {
                found = &s_items[i];
                break;
            }
        }
        if (!found) continue;
        lv_obj_t* cell = mos_obj(s_recent);
        lv_obj_set_pos(cell, x, 30);
        lv_obj_set_size(cell, icon, icon);
        lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t* tile = mos_obj(cell);
        lv_obj_set_size(tile, icon, icon);
        if (!fill_tile(tile, found, icon)) mos_tile_style(tile, MOS_TILE_R, 1);
        lv_obj_add_event_cb(cell, item_click_cb, LV_EVENT_CLICKED, (void*)found);
        x += icon + 24;
    }
}

/* -------------------------------------------------------- empty state ----
 * One line under the two tiles, in the caption voice. It is not a card and it
 * does not shout: the tiles above are the action.
 */
static void build_empty_hint(void) {
    const int32_t w = panel_w();
    lv_obj_t* hint = mos_label(s_grid,
                               "Copy .mospkg packages to the SD card under\n"
                               "/metalio/e-ink/apps, then restart Mos.",
                               mos_font_caption());
    lv_obj_set_pos(hint, MOS_MARGIN, grid_top() - MOS_SB_H + MOS_ROW_PITCH + 4);
    lv_obj_set_width(hint, w - 2 * MOS_MARGIN);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_MODE_WRAP);
}

/* --------------------------------------------------------------- build --- */

void mos_home_update_clock(void) { card_apply(); }

/* (Re)creates every child of s_home for the current s_variant. Safe to call
 * while the home screen is hidden (Settings open): it only touches home's own
 * subtree. */
static void build_layout(void) {
    if (!s_home) return;
    const int32_t w = panel_w();
    const int32_t h = panel_h();

    lv_obj_clean(s_home);
    s_grid = NULL;
    s_dots = NULL;
    s_pinned = NULL;
    s_recent = NULL;
    s_band = NULL;
    memset(&s_card, 0, sizeof(s_card));

    load_firmware(0);
    s_band_on = s_fw_count > 0;
    if (s_band_on) {
        s_band = mos_obj(s_home);
        lv_obj_set_pos(s_band, 0, FW_BAND_TOP - MOS_SB_H);
        lv_obj_set_size(s_band, w, FW_BAND_H);
    }

    if (s_variant == 1) build_card();

    s_grid = mos_obj(s_home);
    lv_obj_set_pos(s_grid, 0, 0);
    lv_obj_set_size(s_grid, w, h - MOS_SB_H);

    if (s_variant == 2) {
        s_recent = mos_obj(s_home);
        lv_obj_set_pos(s_recent, 0, dots_y() - MOS_RECENT_H - MOS_SB_H);
        lv_obj_set_size(s_recent, w, MOS_RECENT_H);
    }

    s_dots = mos_obj(s_home);
    lv_obj_set_pos(s_dots, 0, dots_y() - MOS_SB_H);
    lv_obj_set_size(s_dots, w, 10);

    s_pinned = mos_obj(s_home);
    lv_obj_set_pos(s_pinned, 0, pinned_y() - MOS_SB_H);
    lv_obj_set_size(s_pinned, w, MOS_PINNED_ICON);

    /* Hairline above the dock: the pinned row reads as a place, not as more
     * grid. Never a strip, never translucent (DESIGN.md). */
    lv_obj_t* rule = mos_obj(s_home);
    lv_obj_set_pos(rule, MOS_MARGIN, pinned_y() - 12 - MOS_SB_H);
    lv_obj_set_size(rule, w - 2 * MOS_MARGIN, 1);
    lv_obj_set_style_bg_color(rule, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
    lv_obj_move_background(rule); /* under the icons if anything overlaps */

    mos_home_refresh();
}

void mos_home_build(lv_obj_t* screen) {
    const int32_t w = panel_w();
    const int32_t h = panel_h();

    s_home = mos_obj(screen);
    lv_obj_set_pos(s_home, 0, MOS_SB_H);
    lv_obj_set_size(s_home, w, h - MOS_SB_H);
    lv_obj_set_style_bg_color(s_home, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_home, LV_OPA_COVER, 0);

    s_variant = mos_home_variant(); /* persisted setting, seeded by MOS_HOME_VARIANT */
    build_layout();
}

void mos_home_refresh(void) {
    if (!s_home) return;
    const int64_t t0 = esp_timer_get_time();
    load_items();
    const int64_t t1 = esp_timer_get_time();
    /* A firmware installed or removed adds or drops the band: new geometry. */
    if ((s_fw_count > 0) != s_band_on) {
        build_layout();
        return;
    }

    /* A reinstall (or a new app) changes the signature: drop the artwork cache
     * only after the tiles that point into it are gone. */
    if (s_items_sig != s_icons_sig) {
        s_icons_sig = s_items_sig;
        if (s_grid) lv_obj_clean(s_grid);
        if (s_pinned) lv_obj_clean(s_pinned);
        if (s_recent) lv_obj_clean(s_recent);
        if (s_band) lv_obj_clean(s_band);
        mos_icons_reset();
    }

    const int pages = page_count();
    if (s_page >= pages) s_page = pages - 1;
    if (s_page < 0) s_page = 0;

    if (s_grid) {
        lv_obj_clean(s_grid);
        if (s_app_count == 0) s_page = 0;
        build_page();
        if (s_app_count == 0) build_empty_hint();
    }
    if (s_variant == 2) build_recent();
    build_band();
    build_pinned();
    build_dots();
    mos_home_update_clock();
    const int64_t t2 = esp_timer_get_time();
    ESP_LOGI(TAG, "home v%d (%s): %d apps, %d items, %d firmware, %d/page, page %d/%d", s_variant,
             mos_home_variant_name(s_variant), s_app_count, s_item_count, s_fw_count, s_per_page, s_page + 1,
             pages);
    ESP_LOGI(TAG, "home rebuild %lld ms (items %lld, widgets %lld) icon sd reads=%d",
             (long long)((t2 - t0) / 1000), (long long)((t1 - t0) / 1000), (long long)((t2 - t1) / 1000),
             mos_icons_take_disk_reads());
}

void mos_home_page(int delta) {
    const int pages = page_count();
    if (pages <= 1) return;
    int page = s_page + delta;
    if (page < 0) page = pages - 1;
    if (page >= pages) page = 0;
    if (page == s_page) return;
    s_page = page;
    if (s_app_count > 0) build_page();
    build_dots();
    mos_display_request_transition();
}

void mos_home_show(bool show) {
    if (!s_home) return;
    if (show) {
        lv_obj_clear_flag(s_home, LV_OBJ_FLAG_HIDDEN);
        mos_home_refresh();
        mos_display_request_transition();
    } else {
        lv_obj_add_flag(s_home, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ------------------------------------------------------------ dock pins --- */

bool mos_home_dock_pinned(const char* id) {
    const char* ids[MAX_ITEMS];
    for (int i = 0; i < s_item_count; ++i) ids[i] = s_items[i].id;
    return mos_dock_is_pinned(ids, s_item_count, id);
}

bool mos_home_dock_set(const char* id, bool pinned) {
    const char* ids[MAX_ITEMS];
    for (int i = 0; i < s_item_count; ++i) ids[i] = s_items[i].id;
    if (!mos_dock_set_pinned(ids, s_item_count, id, pinned)) return false;
    if (s_home) build_pinned();
    return true;
}
