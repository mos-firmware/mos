/*
 * Shell preview stage "fwroles": reader + writer firmware cards in the band
 * above the apps (never in the grid or dock), dock pins, wrong-role refusal
 * message, the single-role layout and the band's absence with no firmware.
 *
 * Driven from host_main.c through a small ops table (its helpers are static
 * there). The role API is stubbed in host_stubs.c: role 0 is host_firmware, role
 * 1 is host_firmware_writer, and the stub refuses a reader image for the writer
 * (and the reverse) with the same text as os/components/firmware.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"

#include "mos_firmware.h"
#include "shell_internal.h"
#include "shell_firmware_items.h"
#include "sim_display.h"

typedef struct {
    lv_obj_t* (*find)(lv_obj_t*, const lv_obj_class_t*, const char*);
    bool (*click)(lv_obj_t*, const char*);
    void (*advance)(uint32_t);
    int (*expect)(bool, const char*);
} fwroles_ops_t;

extern mos_firmware_status_t host_firmware, host_firmware_writer;
extern int host_firmware_roles, host_firmware_requests;
extern int host_firmware_role_requests[2];
extern mos_firmware_role_t host_firmware_last_role;
extern mos_firmware_action_t host_firmware_action;
extern char host_pinned[160];
void host_preview_set_apps(int count);

static const fwroles_ops_t* O;
static int fails;
#define CHECK(cond, what) (fails += O->expect((cond), (what)))

static void set_fw(mos_firmware_status_t* f, const char* name, const char* id, const char* version,
                   uint32_t slot) {
    memset(f, 0, sizeof(*f));
    f->enabled = true;
    f->installed = true;
    snprintf(f->name, sizeof(f->name), "%s", name);
    snprintf(f->id, sizeof(f->id), "%s", id);
    snprintf(f->version, sizeof(f->version), "%s", version);
    snprintf(f->source, sizeof(f->source), "%s.bin", id);
    f->size = 5000000;
    f->slot = slot;
}

static lv_obj_t* label_cell(lv_obj_t* root, const char* text) {
    lv_obj_t* obj = O->find(root, &lv_label_class, text);
    while (obj && !lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE)) obj = lv_obj_get_parent(obj);
    return obj;
}

static const void* cell_icon(lv_obj_t* cell) {
    lv_obj_t* img = cell ? O->find(cell, &lv_image_class, NULL) : NULL;
    return img ? lv_image_get_src(img) : NULL;
}

static void collect_dock(lv_obj_t* o, lv_obj_t** out, int* n) {
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE) && a.y1 >= 1100 && *n < 8) {
        out[(*n)++] = o;
        return;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) collect_dock(lv_obj_get_child(o, i), out, n);
}

/* Dock cells left to right. */
static int dock(lv_obj_t* scr, lv_obj_t** cells) {
    lv_obj_update_layout(scr);
    int n = 0;
    collect_dock(scr, cells, &n);
    for (int i = 1; i < n; ++i) {
        for (int j = i; j > 0 && lv_obj_get_x(cells[j]) < lv_obj_get_x(cells[j - 1]); --j) {
            lv_obj_t* t = cells[j];
            cells[j] = cells[j - 1];
            cells[j - 1] = t;
        }
    }
    return n;
}

static void home_with_pins(const char* pins) {
    snprintf(host_pinned, sizeof(host_pinned), "%s", pins);
    mos_home_refresh();
    O->advance(100);
}


int host_fwroles_test(const fwroles_ops_t* ops, const char* out) {
    O = ops;
    fails = 0;
    lv_obj_t* scr = lv_screen_active();
    lv_obj_t* cells[8];

    host_preview_set_apps(3);
    host_firmware_roles = 2;
    host_pinned[0] = '\0';
    set_fw(&host_firmware, "CrossPoint", "crosspoint", "reader-1", 0x490000);
    set_fw(&host_firmware_writer, "MicroSlate", "microslate", "writer-1", 0xa30000);
    mos_settings_show(false);
    mos_home_show(true);
    O->advance(100);

    /* ---- two cards with their own artwork, reader first ------------------- */
    lv_obj_t* cp = label_cell(scr, "CrossPoint");
    lv_obj_t* ms = label_cell(scr, "MicroSlate");
    CHECK(cp && ms, "Home shows one card per resident firmware");
    const void* cp_icon = mos_icon_for_firmware("crosspoint");
    const void* ms_icon = mos_icon_for_firmware("microslate");
    CHECK(cp_icon && ms_icon && cp_icon != ms_icon, "reader and writer have distinct brand artwork");
    CHECK(cell_icon(cp) == cp_icon && cell_icon(ms) == ms_icon, "each card shows its own icon");
    CHECK(cp && ms && (lv_obj_get_y(cp) < lv_obj_get_y(ms) ||
                       (lv_obj_get_y(cp) == lv_obj_get_y(ms) && lv_obj_get_x(cp) < lv_obj_get_x(ms))),
          "reader card comes before the writer card");
    lv_obj_t* first_app = label_cell(scr, MOS_READER_NAME);
    lv_obj_update_layout(scr);
    lv_area_t cp_a = {0}, ms_a = {0}, app_a = {0};
    if (cp) lv_obj_get_coords(cp, &cp_a);
    if (ms) lv_obj_get_coords(ms, &ms_a);
    if (first_app) lv_obj_get_coords(first_app, &app_a);
    CHECK(cp && ms && first_app && cp_a.y1 == ms_a.y1 && cp_a.y1 < MOS_GRID_TOP && ms_a.y2 < app_a.y1 &&
              app_a.y1 > MOS_GRID_TOP + 100 && lv_area_get_width(&cp_a) > 2 * MOS_ICON_SZ,
          "firmware cards are wide, side by side above the apps, which move down below the band");
    CHECK(O->find(scr, &lv_label_class, "Reader") && O->find(scr, &lv_label_class, "Writer") &&
              !O->find(scr, &lv_label_class, "Reader firmware"),
          "each half-width firmware card names its role briefly");
    CHECK(!O->find(scr, &lv_label_class, "CrossPoint [FW]") && !O->find(scr, &lv_label_class, "MicroSlate [FW]"),
          "firmware cards keep the plain name (no [FW] suffix)");
    CHECK(mos_icon_for_firmware("unknownfw") == NULL, "unknown firmware ids fall back to the generic tile");

    /* ---- default dock: the first apps, never a firmware ------------------- */
    int n = dock(scr, cells);
    bool no_fw = n == 4;
    for (int i = 0; i < n; ++i) no_fw = no_fw && cell_icon(cells[i]) != cp_icon && cell_icon(cells[i]) != ms_icon;
    CHECK(no_fw, "default dock is the first four items and holds no firmware");
    char frame[512];
    snprintf(frame, sizeof(frame), "%s/fwroles-home.png", out);
    CHECK(sim_display_snapshot(frame), "reader+writer Home renders to a 1-bit frame");

    /* ---- saved order, duplicates, unknown ids, size cap, fallback --------- */
    home_with_pins("settings,fw:microslate,reader,settings");
    n = dock(scr, cells);
    CHECK(n == 2 && cell_icon(cells[0]) == NULL && cell_icon(cells[1]) != ms_icon,
          "saved pins show in saved order without duplicates; an old firmware pin is skipped");
    home_with_pins("reader,fw:crosspoint,gone,fw:microslate,web,settings,addapp");
    n = dock(scr, cells);
    no_fw = n == 4;
    for (int i = 0; i < n; ++i) no_fw = no_fw && cell_icon(cells[i]) != cp_icon && cell_icon(cells[i]) != ms_icon;
    CHECK(no_fw, "unknown and firmware pins are skipped and the dock stops at four");
    home_with_pins("gone,nothing");
    n = dock(scr, cells);
    no_fw = n == 4;
    for (int i = 0; i < n; ++i) no_fw = no_fw && cell_icon(cells[i]) != cp_icon && cell_icon(cells[i]) != ms_icon;
    CHECK(no_fw, "pins that match nothing fall back to the first four items");

    /* ---- Settings > Firmwares > role detail (no dock actions) ------------- */
    home_with_pins("");
    mos_home_show(false);
    mos_settings_show(true);
    CHECK(O->click(scr, "Firmwares"), "open Settings > Firmwares");
    CHECK(O->find(scr, &lv_label_class, "READER") && O->find(scr, &lv_label_class, "WRITER") &&
              O->find(scr, &lv_label_class, "CrossPoint") && O->find(scr, &lv_label_class, "MicroSlate") &&
              O->find(scr, &lv_label_class, "Update mOS from SD") &&
              !O->find(scr, &lv_label_class, "Install from SD"),
          "Firmwares has a Reader and a Writer section and the mOS update");
    CHECK(O->click(scr, "MicroSlate"), "open the writer");
    CHECK(O->find(scr, &lv_label_class, "Writer firmware") && O->find(scr, &lv_label_class, "Start firmware") &&
              O->find(scr, &lv_label_class, "Replace from SD") &&
              O->find(scr, &lv_label_class, "Remove (keep data)") &&
              !O->find(scr, &lv_label_class, "Unpin from dock") && !O->find(scr, &lv_label_class, "Pin to dock") &&
              !O->find(scr, &lv_label_class, "Update mOS from SD"),
          "writer detail: start, replace, remove; no dock actions");
    mos_settings_show(false);
    mos_home_show(true);
    O->advance(100);

    /* full dock refuses a fifth pin and leaves the setting alone */
    home_with_pins("reader,calculator,converter,dictionary");
    char before[160];
    snprintf(before, sizeof(before), "%s", host_pinned);
    CHECK(!mos_home_dock_set("web", true) && !strcmp(before, host_pinned),
          "a full dock refuses another pin and keeps the setting");
    CHECK(mos_home_dock_set("converter", false) && !mos_home_dock_set("fw:microslate", true) &&
              !strstr(host_pinned, "fw:"),
          "a firmware card cannot be pinned to the dock");
    CHECK(mos_home_dock_set("web", true) && strstr(host_pinned, "web"), "unpinning frees a slot");

    /* ---- app detail pin toggle (Settings > Apps) -------------------------- */
    home_with_pins("reader,calculator,converter,dictionary");
    mos_home_show(false);
    mos_settings_show(true);
    CHECK(O->click(scr, "Converter") && O->find(scr, &lv_label_class, "Unpin from dock"),
          "app details offers Unpin for a pinned app");
    CHECK(O->click(scr, "Unpin from dock") && !strcmp(host_pinned, "reader,calculator,dictionary") &&
              O->find(scr, &lv_label_class, "Pin to dock"),
          "app unpin persists and flips the button");
    CHECK(O->click(scr, "Pin to dock") && !strcmp(host_pinned, "reader,calculator,dictionary,converter"),
          "app pin persists");

    /* ---- wrong-role refusal ------------------------------------------------ */
    home_with_pins("");
    mos_home_show(false);
    mos_settings_show(true);
    O->click(scr, "Firmwares");
    O->click(scr, "MicroSlate");
    const int requests = host_firmware_requests;
    CHECK(O->click(scr, "Replace from SD") &&
              O->find(scr, &lv_label_class,
                      "Choose a writer firmware (MicroSlate, XType or Draftling) from /firmwares on the SD card."),
          "writer source picker names the writer images");
    CHECK(O->click(scr, "reader.bin") && O->click(scr, "Continue") &&
              host_firmware_last_role == MOS_FIRMWARE_ROLE_WRITER && host_firmware_requests == requests &&
              !host_firmware.busy &&
              O->find(scr, &lv_label_class, "Not a writer firmware. Choose a writer image. Slot unchanged.") &&
              O->find(scr, &lv_label_class, "Writer firmware"),
          "a reader image offered to the writer is refused with a clear message, on the writer page");
    CHECK(O->click(scr, "Back") && O->click(scr, "CrossPoint") && O->click(scr, "Replace from SD") &&
              O->click(scr, "writer.bin") && O->click(scr, "Continue") &&
              host_firmware_last_role == MOS_FIRMWARE_ROLE_READER && host_firmware_requests == requests &&
              O->find(scr, &lv_label_class, "Not a reader firmware. Choose a reader image. Slot unchanged."),
          "a writer image offered to the reader is refused with a clear message");
    CHECK(O->click(scr, "Replace from SD") && O->click(scr, "reader.bin") && O->click(scr, "Continue") &&
              host_firmware_requests == requests + 1 && host_firmware_action == MOS_FIRMWARE_INSTALL &&
              host_firmware_last_role == MOS_FIRMWARE_ROLE_READER && host_firmware.busy &&
              !O->find(scr, &lv_label_class, "Replace from SD"),
          "a matching image starts the install for its role and hides the write actions");
    host_firmware.busy = false;
    host_firmware.message[0] = '\0';
    CHECK(O->click(scr, "Back") && O->click(scr, "MicroSlate") && O->click(scr, "Start firmware") &&
              O->click(scr, "Continue") && host_firmware_action == MOS_FIRMWARE_LAUNCH &&
              host_firmware_last_role == MOS_FIRMWARE_ROLE_WRITER,
          "Settings launch addresses the writer role");
    host_firmware.busy = false;
    host_firmware.message[0] = '\0';
    O->click(scr, "Back");
    O->click(scr, "MicroSlate");
    CHECK(O->click(scr, "Remove (keep data)") && O->click(scr, "Continue") &&
              host_firmware_action == MOS_FIRMWARE_REMOVE && host_firmware_last_role == MOS_FIRMWARE_ROLE_WRITER,
          "Settings remove addresses the writer role");
    host_firmware.busy = false;
    host_firmware.message[0] = '\0';

    /* ---- Home launch per role with the existing protections --------------- */
    mos_settings_show(false);
    mos_home_show(true);
    O->advance(100);
    mos_home_firmware_result(false, "");
    int r0 = host_firmware_role_requests[0], r1 = host_firmware_role_requests[1];
    const int total = host_firmware_requests;
    CHECK(O->click(scr, "MicroSlate") && host_firmware_role_requests[1] == r1 + 1 &&
              host_firmware_role_requests[0] == r0 && host_firmware_action == MOS_FIRMWARE_LAUNCH &&
              host_firmware_last_role == MOS_FIRMWARE_ROLE_WRITER && host_firmware_requests == total + 1 &&
              !O->find(scr, &lv_label_class, "Continue") &&
              O->find(lv_layer_top(), &lv_label_class, "Opening MicroSlate..."),
          "Home writer card launches the writer role directly with opening feedback");
    CHECK(O->click(scr, "MicroSlate") && host_firmware_requests == total + 1,
          "a repeated Home tap dispatches one launch");
    host_firmware.busy = false;
    snprintf(host_firmware.message, sizeof(host_firmware.message), "Firmware could not start. Check or reinstall its image.");
    O->advance(500);
    CHECK(O->find(lv_layer_top(), &lv_label_class, host_firmware.message), "a failed launch shows its error on Home");
    host_firmware.busy = true;
    CHECK(O->click(scr, "CrossPoint") && host_firmware_requests == total + 1, "a busy firmware service blocks Home launches");
    host_firmware.busy = false;
    O->advance(3000);
    CHECK(O->click(scr, "CrossPoint") && host_firmware_role_requests[0] == r0 + 1 &&
              host_firmware_last_role == MOS_FIRMWARE_ROLE_READER,
          "Home reader card launches the reader role");
    host_firmware.busy = false;
    mos_home_firmware_result(false, "");
    host_firmware_writer.pending = true;
    mos_home_refresh();
    CHECK(O->find(scr, &lv_label_class, "CrossPoint") && !O->find(scr, &lv_label_class, "MicroSlate"),
          "a pending role has no card and cannot launch");
    host_firmware_writer.pending = false;

    /* ---- unknown firmware id keeps a generic tile ------------------------- */
    snprintf(host_firmware_writer.id, sizeof(host_firmware_writer.id), "unknownfw");
    snprintf(host_firmware_writer.name, sizeof(host_firmware_writer.name), "Mystery");
    mos_home_refresh();
    lv_obj_t* mystery = label_cell(scr, "Mystery");
    CHECK(mystery && cell_icon(mystery) == NULL, "an unknown firmware id still gets a card with a generic tile");
    set_fw(&host_firmware_writer, "MicroSlate", "microslate", "writer-1", 0xa30000);

    /* ---- single-role layout: one full-width card ------------------------- */
    host_firmware_roles = 1;
    home_with_pins("");
    CHECK(O->find(scr, &lv_label_class, "CrossPoint") && !O->find(scr, &lv_label_class, "MicroSlate"),
          "peer layout shows only the one firmware card");
    cp = label_cell(scr, "CrossPoint");
    lv_obj_update_layout(scr);
    if (cp) lv_obj_get_coords(cp, &cp_a);
    CHECK(cp && lv_area_get_width(&cp_a) > 600 && O->find(scr, &lv_label_class, "Reader firmware"),
          "a single firmware card spans the band and says Reader firmware");
    char single[512];
    snprintf(single, sizeof(single), "%s/fwroles-home-single.png", out);
    CHECK(sim_display_snapshot(single), "single-firmware Home renders to a 1-bit frame");
    /* The single slot holds whatever was installed: the id names its role. */
    set_fw(&host_firmware, "MicroSlate", "microslate", "writer-1", 0x590000);
    mos_home_refresh();
    O->advance(100);
    CHECK(O->find(scr, &lv_label_class, "Writer firmware") && !O->find(scr, &lv_label_class, "Reader firmware"),
          "a writer in the single slot is labelled Writer firmware");
    set_fw(&host_firmware, "Mystery", "unknownfw", "x", 0x590000);
    mos_home_refresh();
    O->advance(100);
    CHECK(O->find(scr, &lv_label_class, "Firmware") && !O->find(scr, &lv_label_class, "Reader firmware"),
          "an unknown image in the single slot is labelled Firmware");
    set_fw(&host_firmware, "CrossPoint", "crosspoint", "reader-1", 0x490000);
    mos_home_refresh();
    O->advance(100);
    n = dock(scr, cells);
    no_fw = n == 4;
    for (int i = 0; i < n; ++i) no_fw = no_fw && cell_icon(cells[i]) != cp_icon && cell_icon(cells[i]) != ms_icon;
    CHECK(no_fw, "peer layout keeps the first-four-items dock");
    CHECK(!mos_firmware_role_start(MOS_FIRMWARE_ROLE_WRITER, MOS_FIRMWARE_LAUNCH, NULL),
          "there is no writer role to start in the peer layout");
    mos_home_show(false);
    mos_settings_show(true);
    CHECK(O->click(scr, "Firmwares") && O->find(scr, &lv_label_class, "Install from SD") &&
              O->find(scr, &lv_label_class, "Update mOS from SD") && !O->find(scr, &lv_label_class, "READER") &&
              !O->find(scr, &lv_label_class, "Pin to dock") && !O->find(scr, &lv_label_class, "Unpin from dock"),
          "peer layout Firmwares page is the single-firmware page");
    mos_settings_show(false);
    mos_home_show(true);

    /* ---- no firmware installed: no band, the grid starts at the top ------- */
    host_firmware.installed = false;
    mos_home_refresh();
    O->advance(100);
    first_app = label_cell(scr, MOS_READER_NAME);
    lv_obj_update_layout(scr);
    if (first_app) lv_obj_get_coords(first_app, &app_a);
    CHECK(!O->find(scr, &lv_label_class, "CrossPoint") && !O->find(scr, &lv_label_class, "Reader firmware") &&
              first_app && app_a.y1 == MOS_GRID_TOP,
          "with no firmware the band is gone and the apps start under the status line");
    host_firmware.installed = true;
    mos_home_refresh();
    O->advance(100);
    CHECK(O->find(scr, &lv_label_class, "Reader firmware"), "installing a firmware brings the band back");
    host_firmware_roles = 1;
    host_pinned[0] = '\0';

    printf("firmware roles selftest: %s\n", fails ? "FAILED" : "ok");
    return fails;
}
