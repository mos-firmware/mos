/*
 * Host preview for W34 (phone home + top-edge shades).
 *
 * Compiles the real shell sources (home, chrome, settings, overlay, shade,
 * bundled fonts) against stub HAL/services/runtime and LVGL 9.5, renders into
 * a 684x1216 1-bit buffer and writes the same PNGs the README references:
 *
 *   home-A-empty-state.png          home grid with no packages installed
 *   home-A-grid.png                 home grid with twelve apps
 *   shade-notifications.png         notifications + continue-reading card
 *   shade-notifications-empty.png   no book, no notifications
 *   shade-controls.png              control centre
 *
 * Usage: ./preview <out-dir> [all|empty|nowplaying|...]
 * "all" also renders the home frames; "empty" only the empty shade, so a fresh
 * process gives an empty notification ring; "nowplaying" drives the real
 * control-centre controls against the seeded audio session and exits 10 on a
 * failed check.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <dirent.h>

#include <lvgl.h>

#include "sim_display.h"
#include "mos_firmware.h"
#include "mos_audio.h"
#include "shell_internal.h"
#include "shell_refresh.h"
#include "shell_follow.h"
#include "mos_fileshare.h"
#include "mos_runtime.h"
#include "mos_services.h"
#include "host_stubs.h"

/* Implemented in host_stubs.c */
void host_preview_set_apps(int count);
void host_preview_reset_apps_state(void);
void host_fail_next_remove(void);
int host_remove_calls(void);
const char* host_removed_id(void);
bool host_removed_keep_data(void);
int host_open_calls(void);
void host_addapp_reset(void);
void host_addapp_finish(bool ok, const char* message);
int host_addapp_calls(void);
bool host_addapp_busy(void);
const char* host_addapp_last_path(void);
void host_preview_set_reader(bool on);
void host_preview_set_home_variant(int variant);
int host_canvas_input_test(void);
typedef struct {
    lv_obj_t* (*find)(lv_obj_t*, const lv_obj_class_t*, const char*);
    bool (*click)(lv_obj_t*, const char*);
    void (*advance)(uint32_t);
    int (*expect)(bool, const char*);
} fwroles_ops_t;
int host_fwroles_test(const fwroles_ops_t* ops, const char* out);

static const char* s_out = "out";

static int expect(bool cond, const char* what) {
    printf("%s  %s\n", cond ? "PASS" : "FAIL", what);
    return cond ? 0 : 1;
}

static void touch(mos_hal_touch_phase_t phase, int32_t x, int32_t y, bool* consumed) {
    mos_hal_touch_t ev = {.x = x, .y = y, .phase = phase, .fingers = 1};
    const bool swallow = mos_shell_shade_touch(&ev, 684, 1216);
    if (consumed) *consumed = swallow;
}

static mos_ui_mode_t test_mode = MOS_UI_HOME;
mos_ui_mode_t mos_shell_mode(void) { return test_mode; }

static int refresh_selftest(void) {
    shell_refresh_t r = {0};
    int fails = 0;
    fails += expect(shell_refresh_pick(&r, false) == MOS_HAL_REFRESH_FAST &&
                    shell_refresh_pick(&r, true) == MOS_HAL_REFRESH_PARTIAL,
                    "small input stays fast and large redraws use balanced DU");
    for (int i = 0; i < 140; ++i) {
        shell_refresh_request(&r, MOS_HAL_REFRESH_PARTIAL);
        mos_hal_refresh_t mode = shell_refresh_pick(&r, true);
        if (mode != MOS_HAL_REFRESH_FAST) return expect(false, "no flashes during gameplay");
        shell_refresh_done(&r, mode, 0);
    }
    r.transition = true;
    shell_refresh_request(&r, MOS_HAL_REFRESH_PARTIAL);
    fails += expect(shell_refresh_pick(&r, true) == MOS_HAL_REFRESH_FULL,
                    "Home gets its due cleanup despite a pending app hint");
    shell_refresh_done(&r, MOS_HAL_REFRESH_FULL, 0);
    r.transition = true;
    fails += expect(shell_refresh_pick(&r, true) == MOS_HAL_REFRESH_PARTIAL,
                    "next menu uses balanced DU without another flash");
    shell_refresh_done(&r, MOS_HAL_REFRESH_PARTIAL, 0);
    r.full = true;
    shell_refresh_request(&r, MOS_HAL_REFRESH_FAST);
    fails += expect(shell_refresh_pick(&r, true) == MOS_HAL_REFRESH_FULL,
                    "keyboard dismissal wins over a late fast hint");
    shell_refresh_request(&r, MOS_HAL_REFRESH_CLEAN);
    shell_refresh_request(&r, MOS_HAL_REFRESH_FULL);
    fails += expect(shell_refresh_pick(&r, true) == MOS_HAL_REFRESH_CLEAN,
                    "manual clean survives a coalesced full request");
    shell_refresh_done(&r, MOS_HAL_REFRESH_CLEAN, -3);
    fails += expect(shell_refresh_pick(&r, false) == MOS_HAL_REFRESH_CLEAN,
                    "failed draw recovers from white");
    shell_refresh_done(&r, MOS_HAL_REFRESH_CLEAN, 0);
    fails += expect(shell_refresh_pick(&r, false) == MOS_HAL_REFRESH_FAST && !r.partials,
                    "successful clean clears outstanding requests");
    for (int i = 0; i < 15; ++i) {
        r.transition = r.reading = true;
        mos_hal_refresh_t mode = shell_refresh_pick(&r, true);
        if (mode != MOS_HAL_REFRESH_PARTIAL) return expect(false, "ordinary page turn stays partial");
        shell_refresh_done(&r, mode, 0);
    }
    r.transition = r.reading = true;
    fails += expect(shell_refresh_pick(&r, true) == MOS_HAL_REFRESH_FULL,
                    "uninterrupted reading allows 15 partials before a full page");
    shell_refresh_done(&r, MOS_HAL_REFRESH_FULL, 0);
    for (int i = 0; i < 3; ++i) {
        r.transition = true;
        shell_refresh_done(&r, shell_refresh_pick(&r, true), 0);
    }
    r.transition = true;
    fails += expect(shell_refresh_pick(&r, true) == MOS_HAL_REFRESH_FULL,
                    "heavy menus get cleanup sooner than reading");
    return fails;
}

/* Exercises the raw-touch state machine without a panel. */
static int gesture_selftest(void) {
    int fails = 0;
    bool swallowed = false;

    /* Left status bar tap. */
    touch(MOS_HAL_TOUCH_DOWN, 120, 20, &swallowed);
    fails += expect(swallowed, "status tap DOWN is swallowed");
    touch(MOS_HAL_TOUCH_UP, 120, 20, &swallowed);
    fails += expect(swallowed && mos_shell_shade_kind() == MOS_SHELL_SHADE_NOTIFICATIONS,
                   "left status tap opens notifications");
    mos_shell_shade_hide_now();

    /* Right status bar tap. */
    touch(MOS_HAL_TOUCH_DOWN, 520, 20, NULL);
    touch(MOS_HAL_TOUCH_UP, 520, 20, NULL);
    fails += expect(mos_shell_shade_kind() == MOS_SHELL_SHADE_CONTROLS,
                   "right status tap opens control centre");
    mos_shell_shade_hide_now();

    /* A drag that starts in the top zone but lower than the status bar. */
    touch(MOS_HAL_TOUCH_DOWN, 120, 70, &swallowed);
    fails += expect(!swallowed, "top-zone DOWN is forwarded while it decides");
    touch(MOS_HAL_TOUCH_MOVE, 120, 140, &swallowed);
    fails += expect(swallowed, "a >60 px drop is consumed");
    touch(MOS_HAL_TOUCH_UP, 120, 140, &swallowed);
    fails += expect(mos_shell_shade_kind() == MOS_SHELL_SHADE_CONTROLS,
                   "top-left drag opens controls");
    mos_shell_shade_hide_now();

    touch(MOS_HAL_TOUCH_DOWN, 280, 500, NULL);
    touch(MOS_HAL_TOUCH_MOVE, 282, 630, NULL);
    touch(MOS_HAL_TOUCH_UP, 282, 630, &swallowed);
    /* Only the top edge pulls the shade; lower down a drag is a scroll. */
    fails += expect(!swallowed && mos_shell_shade_kind() == MOS_SHELL_SHADE_NONE,
                    "mid-screen swipe down on Home stays a scroll");
    mos_shell_shade_hide_now();

    test_mode = MOS_UI_APP;
    touch(MOS_HAL_TOUCH_DOWN, 80, 10, NULL);
    touch(MOS_HAL_TOUCH_MOVE, 90, 120, NULL);
    touch(MOS_HAL_TOUCH_UP, 90, 120, NULL);
    fails += expect(mos_shell_shade_kind() == MOS_SHELL_SHADE_CONTROLS,
                    "in-app swipe from left status bar opens controls");
    mos_shell_shade_hide_now();

    /* A drag lower down must stay with the app. */
    touch(MOS_HAL_TOUCH_DOWN, 120, 200, &swallowed);
    touch(MOS_HAL_TOUCH_MOVE, 120, 290, &swallowed);
    fails += expect(!swallowed && mos_shell_shade_kind() == MOS_SHELL_SHADE_NONE,
                   "a drag at y=200 stays with the app");
    touch(MOS_HAL_TOUCH_UP, 120, 290, NULL);
    test_mode = MOS_UI_HOME;

    /* Swipe up inside the sheet closes. */
    touch(MOS_HAL_TOUCH_DOWN, 120, 20, NULL);
    touch(MOS_HAL_TOUCH_UP, 120, 20, NULL);
    touch(MOS_HAL_TOUCH_DOWN, 300, 120, &swallowed);
    fails += expect(!swallowed, "touch inside the sheet reaches its buttons");
    touch(MOS_HAL_TOUCH_MOVE, 300, 40, &swallowed);
    fails += expect(swallowed, "swipe up is consumed");
    touch(MOS_HAL_TOUCH_UP, 300, 40, &swallowed);
    fails += expect(mos_shell_shade_kind() == MOS_SHELL_SHADE_NONE, "swipe up closes the sheet");

    /* Tap outside closes. */
    touch(MOS_HAL_TOUCH_DOWN, 120, 20, NULL);
    touch(MOS_HAL_TOUCH_UP, 120, 20, NULL);
    touch(MOS_HAL_TOUCH_DOWN, 300, 900, &swallowed);
    fails += expect(swallowed, "tap outside is swallowed");
    touch(MOS_HAL_TOUCH_UP, 300, 900, NULL);
    fails += expect(mos_shell_shade_kind() == MOS_SHELL_SHADE_NONE, "tap outside closes the sheet");

    printf("gesture selftest: %s\n", fails == 0 ? "ok" : "FAILED");
    return fails;
}

static void shot(const char* name) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s.png", s_out, name);
    sim_display_pump();
    if (sim_display_snapshot(path)) {
        printf("wrote %s\n", path);
    } else {
        fprintf(stderr, "snapshot failed: %s\n", path);
    }
}

void host_wifi_reset(void);
int host_wifi_joins(void);
int host_wifi_scans(void);
bool host_light_matches(int light, int warmth);
void host_fail_next_light_write(void);

/* A manual tick lets the Wi-Fi page's fast poll (300 ms) run on demand; the
 * real harness tick would need a sleep per scan result. */
static uint32_t wifi_time;
static uint32_t wifi_tick(void) { return wifi_time; }
static void wifi_advance(uint32_t ms) {
    wifi_time += ms;
    sim_display_pump();
}

static lv_obj_t* find_control(lv_obj_t* parent, const lv_obj_class_t* cls, const char* text) {
    if (lv_obj_has_flag(parent, LV_OBJ_FLAG_HIDDEN)) return NULL;
    if (lv_obj_check_type(parent, cls) && (!text || !strcmp(lv_label_get_text(parent), text))) return parent;
    for (uint32_t i = 0; i < lv_obj_get_child_count(parent); ++i) {
        lv_obj_t* match = find_control(lv_obj_get_child(parent, i), cls, text);
        if (match) return match;
    }
    return NULL;
}

static bool click_label(lv_obj_t* root, const char* text) {
    lv_obj_t* obj = find_control(root, &lv_label_class, text);
    while (obj && !lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE)) obj = lv_obj_get_parent(obj);
    if (!obj) return false;
    lv_obj_send_event(obj, LV_EVENT_CLICKED, NULL);
    return true;
}

/* Settings view changes are deferred to the next timer handler so the clicked
 * row/button is not deleted inside its own event. Pump it like the device loop. */
static bool click_label_pump(lv_obj_t* root, const char* text) {
    const bool ok = click_label(root, text);
    sim_display_pump();
    return ok;
}

extern int host_camera_error;
void host_camera_run(void);
static void camera_finish(void) {host_camera_run();wifi_advance(150);}
static int camera_selftest(void) {
    extern int host_camera_captures,host_camera_qr_fixture;
    wifi_time=lv_tick_get();lv_tick_set_cb(wifi_tick);
    mos_home_show(false);mos_settings_show(false);
    int fails=expect(mos_camera_open("camera"),"QR scanner opens");
    lv_obj_t* root=mos_shell_app_root();
    fails+=expect(find_control(root,&lv_label_class,"QR Scanner")!=NULL,"QR scanner title");
    fails+=expect(find_control(root,&lv_label_class,"Take photo")==NULL,"no photo controls");
    shot("qr-start");
    wifi_advance(150);camera_finish();
    fails+=expect(host_camera_captures==1,"opening captures and scans automatically");
    fails+=expect(find_control(root,&lv_image_class,NULL)!=NULL,"no-code frame shows preview");
    wifi_advance(3200);click_label(root,"Pause");camera_finish();
    int before=host_camera_captures;
    wifi_advance(4000);camera_finish();
    fails+=expect(host_camera_captures==before,"pause lets current frame finish and stops new captures");
    click_label(root,"Resume");wifi_advance(150);host_camera_error=263;camera_finish();host_camera_error=0;
    fails+=expect(find_control(root,&lv_label_class,"Resume")!=NULL,"sensor error pauses scanner");
    before=host_camera_captures;wifi_advance(4000);camera_finish();
    fails+=expect(host_camera_captures==before,"sensor failure stops retries");
    host_camera_qr_fixture=1;click_label(root,"Scan again");wifi_advance(150);camera_finish();
    fails+=expect(find_control(root,&lv_label_class,"https://example.org/mos")!=NULL,"real decoder result shown");
    fails+=expect(find_control(root,&lv_label_class,"Link")!=NULL,"URL identified for review");
    fails+=expect(find_control(root,&lv_label_class,"Open in Web")!=NULL,"link result shows Open in Web");
    fails+=expect(find_control(root,&lv_label_class,"Save to Notes")!=NULL,"link result shows Save to Notes");
    host_intents_reset_mock();
    fails+=expect(click_label(root,"Save to Notes"),"save button clickable");
    fails+=expect(host_intents_submit_call_count()==1,"Save submits one intent");
    {
        const mos_intent_t* in = host_intents_last_submitted();
        fails+=expect(in && in->action == MOS_INTENT_EDIT_DAILY_NOTE,"Save action is edit-daily-note");
        fails+=expect(in && strcmp(in->quote,"https://example.org/mos")==0,"Save quote matches decoded text");
        fails+=expect(in && strcmp(in->date,"2026-12-17")==0,"Save date is validated local date");
        fails+=expect(in && (in->flags & MOS_INTENT_FLAG_RETURN_TO_ORIGIN)==0,"Save has no return-to-origin");
    }
    fails+=expect(click_label(root,"Open in Web"),"open button clickable");
    wifi_advance(150);
    fails+=expect(mos_shell_web_visible(),"Open in Web opens Web screen");
    mos_shell_web_close();
    fails+=expect(mos_camera_open("camera"),"reopen camera after web test");
    wifi_advance(3200);camera_finish();
    shot("qr-result");
    before=host_camera_captures;wifi_advance(4000);camera_finish();
    fails+=expect(host_camera_captures==before,"successful decode stops scanning");
    host_camera_qr_fixture=0;click_label(root,"Scan again");
    fails+=expect(find_control(root,&lv_label_class,"https://example.org/mos")==NULL,"scan again clears result");
    wifi_advance(150);camera_finish();
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    before=host_camera_captures;wifi_advance(4000);camera_finish();
    fails+=expect(host_camera_captures==before,"open shade suspends scanning");
    mos_shell_shade_hide_now();wifi_advance(150);camera_finish();
    fails+=expect(host_camera_captures==before+1,"closing shade resumes scanning");
    mos_side_key(MOS_HAL_KEY_POWER);
    before=host_camera_captures;wifi_advance(4000);camera_finish();
    fails+=expect(host_camera_captures==before,"sleep suspends scanning");
    mos_screen_wake();wifi_advance(150);camera_finish();
    fails+=expect(host_camera_captures==before+1,"wake resumes scanning");
    mos_shell_overlay_show_now(MOS_SHELL_OVERLAY_INCOMING_CALL,"Caller","123");
    before=host_camera_captures;wifi_advance(4000);camera_finish();
    fails+=expect(host_camera_captures==before,"call suspends scanning");
    mos_shell_overlay_hide_now();wifi_advance(150);camera_finish();
    fails+=expect(host_camera_captures==before+1,"ending call resumes scanning");
    wifi_advance(3200);mos_camera_close();
    fails+=expect(!mos_camera_visible(),"scanner closes during capture");
    fails+=expect(!mos_camera_open("camera"),"reopen waits for pending worker");
    camera_finish();
    fails+=expect(!mos_camera_visible(),"late completion does not reopen scanner");
    fails+=expect(mos_camera_open("camera"),"reopen after completion succeeds");
    wifi_advance(3200);camera_finish();
    shot("qr-preview");
    mos_camera_close();
    return fails;
}

int host_brightness(void);
int host_volume_level(void);
int host_volume_saves(void);
static bool meter_touch(mos_hal_touch_phase_t phase, int x, int y) {
    mos_hal_touch_t ev = {.x = x, .y = y, .phase = phase, .fingers = 1};
    return mos_volume_touch(&ev);
}
static uint32_t side_time;
static uint32_t side_tick(void) { return side_time; }

static int side_selftest(void) {
    side_time = lv_tick_get();
    lv_tick_set_cb(side_tick);
    host_preview_set_apps(12);
    mos_home_refresh();
    int fails = expect(!mos_side_key(MOS_HAL_KEY_DOWN) && host_volume_level() == 60,
                       "cover-glass next stays a navigation key");
    mos_side_key(MOS_HAL_KEY_VOLUME_UP);
    fails += expect(host_volume_level() == 70 && find_control(lv_layer_sys(), &lv_label_class, "70"),
                    "volume up changes gain and shows meter");
    shot("volume-side");
    int writes = host_volume_saves();
    fails += expect(!meter_touch(MOS_HAL_TOUCH_DOWN, 300, 580) &&
                    !meter_touch(MOS_HAL_TOUCH_MOVE, 620, 580) &&
                    !meter_touch(MOS_HAL_TOUCH_UP, 620, 580), "drag from app stays with app");
    fails += expect(meter_touch(MOS_HAL_TOUCH_DOWN, 620, 600) &&
                    meter_touch(MOS_HAL_TOUCH_MOVE, 625, 602) && host_volume_level() == 70,
                    "touch and minor jitter leave volume unchanged");
    side_time += 3500;
    sim_display_pump();
    fails += expect(meter_touch(MOS_HAL_TOUCH_MOVE, 620, 539) && host_volume_level() == 90,
                    "upward drag raises gain even after original timeout");
    fails += expect(meter_touch(MOS_HAL_TOUCH_MOVE, 480, 661) && host_volume_level() == 50 &&
                    host_volume_saves() == writes, "downward drag stays captured without flash writes");
    fails += expect(meter_touch(MOS_HAL_TOUCH_UP, 480, 661) && host_volume_saves() == writes + 1,
                    "release outside saves once");
    meter_touch(MOS_HAL_TOUCH_DOWN, 620, 600);
    meter_touch(MOS_HAL_TOUCH_MOVE, 620, 100);
    fails += expect(host_volume_level() == 100, "drag clamps to maximum");
    meter_touch(MOS_HAL_TOUCH_MOVE, 620, 900);
    fails += expect(host_volume_level() == 0, "drag clamps to mute");
    meter_touch(MOS_HAL_TOUCH_UP, 620, 687);
    fails += expect(host_volume_level() == 70, "drag reverses immediately from limit");
    side_time += 1800;
    mos_side_key(MOS_HAL_KEY_VOLUME_DOWN);
    side_time += 1200;
    sim_display_pump();
    fails += expect(host_volume_level() == 60 && find_control(lv_layer_sys(), &lv_label_class, "60"),
                    "volume down resets dismissal timer");
    side_time += 1600;
    sim_display_pump();
    fails += expect(!find_control(lv_layer_sys(), &lv_label_class, "60"), "meter auto-hides");
    fails += expect(!meter_touch(MOS_HAL_TOUCH_DOWN, 620, 600), "hidden meter passes touch through");
    for (int i = 0; i < 8; i++) mos_side_key(MOS_HAL_KEY_VOLUME_UP);
    fails += expect(host_volume_level() == 100, "volume clamps at 100");
    for (int i = 0; i < 12; i++) mos_side_key(MOS_HAL_KEY_VOLUME_DOWN);
    fails += expect(host_volume_level() == 0, "volume clamps at zero");
    mos_side_key(MOS_HAL_KEY_POWER);
    fails += expect(mos_screen_asleep() && host_brightness() == 0, "top AI key sleeps and darkens the lamp");
    shot("screen-sleep");
    fails += expect(mos_side_key(MOS_HAL_KEY_HOME) && mos_side_key(MOS_HAL_KEY_VOLUME_UP) &&
                    mos_screen_asleep() && host_volume_level() == 0, "sleep ignores other keys");
    mos_side_key(MOS_HAL_KEY_POWER);
    fails += expect(!mos_screen_asleep() && host_light_matches(60, 30), "top AI key wakes and restores light");
    fails += expect(!mos_side_key(MOS_HAL_KEY_TOP) && !mos_screen_asleep(), "top button goes Home while awake");
    mos_side_key(MOS_HAL_KEY_LIGHT);
    fails += expect(host_light_matches(0, 30) && !mos_shell_shade_visible(), "lower button turns the light off");
    mos_screen_sleep();
    fails += expect(mos_side_key(MOS_HAL_KEY_TOP) && !mos_screen_asleep() && host_light_matches(0, 30),
                    "top button wakes and leaves the light off");
    mos_screen_sleep();
    mos_side_key(MOS_HAL_KEY_LIGHT);
    fails += expect(!mos_screen_asleep() && host_light_matches(60, 30), "lower button wakes with the light on");
    mos_screen_sleep();
    mos_side_key(MOS_HAL_KEY_LIGHT);
    fails += expect(!mos_screen_asleep() && host_light_matches(60, 30), "and keeps a light that was on");
    mos_hal_key_id_t got = MOS_HAL_KEY_BACK;
    const mos_hal_key_t top_on = {MOS_HAL_KEY_TOP, true}, top_off = {MOS_HAL_KEY_TOP, false};
    const mos_hal_key_t low_on = {MOS_HAL_KEY_LIGHT, true}, low_off = {MOS_HAL_KEY_LIGHT, false};
    fails += expect(!mos_side_gesture(&top_off, 10, &got) && !mos_side_gesture(&low_off, 10, &got),
                    "a button held since the start does nothing");
    fails += expect(!mos_side_gesture(&top_on, 100, &got) && !mos_side_gesture(NULL, 900, &got) &&
                    mos_side_gesture(&top_off, 950, &got) && got == MOS_HAL_KEY_TOP, "top press");
    fails += expect(!mos_side_gesture(&top_on, 2000, &got) && mos_side_gesture(NULL, 3000, &got) &&
                    got == MOS_HAL_KEY_POWER && !mos_side_gesture(NULL, 3100, &got) &&
                    !mos_side_gesture(&top_off, 3200, &got), "top hold sleeps once");
    fails += expect(!mos_side_gesture(&low_on, 4000, &got) && mos_side_gesture(&low_off, 4200, &got) &&
                    got == MOS_HAL_KEY_LIGHT, "lower press");
    fails += expect(!mos_side_gesture(&low_on, 5000, &got) && !mos_side_gesture(&low_off, 7000, &got),
                    "a power-off hold let go leaves the light");
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(click_label(lv_layer_top(), "Sleep") && mos_screen_asleep() &&
                    !mos_shell_shade_visible(), "control centre sleep closes sheet");
    mos_shell_overlay_show_now(MOS_SHELL_OVERLAY_INCOMING_CALL, "Test", "");
    fails += expect(!mos_screen_asleep() && mos_shell_overlay_captures_input(), "incoming call wakes screen");
    return fails;
}

extern bool host_cable, host_awake_requested, host_external_power, host_sleep_drawn, host_drained, host_bt_playing;
extern uint32_t host_power_held_ms;
extern mos_firmware_status_t host_firmware;
extern int host_poweroffs, host_home_calls, host_battery_percent, host_battery_mv, host_cutoffs;
extern bool host_wifi_paused;

/* Let `minutes` pass the way the UI loop does, with no input. */
static void power_wait(uint32_t minutes) {
    for (uint32_t i = 0; i < minutes * 60; ++i) {
        side_time += 1001;
        mos_shell_power_poll();
    }
}

static int power_selftest(void) {
    side_time = lv_tick_get();
    lv_tick_set_cb(side_tick);
    mos_home_refresh();
    int fails = 0;
    power_wait(4);
    mos_shell_power_input();
    power_wait(4);
    fails += expect(!mos_screen_asleep(), "input restarts the auto-sleep timer");
    host_awake_requested = true;
    power_wait(20);
    fails += expect(!mos_screen_asleep(), "a running timer keeps the screen on");
    host_awake_requested = false;
    host_bt_playing = true;
    power_wait(6);
    fails += expect(mos_screen_asleep() && host_brightness() == 0, "unused device sleeps, also during playback");
    power_wait(60);
    fails += expect(!mos_shell_powering_off() && !host_wifi_paused, "playback postpones power-off and keeps Wi-Fi");
    host_bt_playing = false;
    host_external_power = true;
    power_wait(600);
    fails += expect(!mos_shell_powering_off(), "USB power postpones power-off");
    host_external_power = false;
    host_cable = true; /* full battery: the charger reports nothing */
    power_wait(600);
    fails += expect(!mos_shell_powering_off() && !host_wifi_paused, "a computer on the cable keeps the device reachable");
    host_cable = false;
    power_wait(2);
    fails += expect(!mos_shell_powering_off() && host_wifi_paused, "unplugged: Wi-Fi goes off before the power");
    mos_screen_wake();
    power_wait(1);
    fails += expect(!host_wifi_paused, "waking brings Wi-Fi back");
    mos_screen_sleep();
    power_wait(6);
    mos_shell_power_input();
    host_sleep_drawn = false;
    fails += expect(!mos_shell_powering_off(), "still on before the power-off time");
    power_wait(5);
    fails += expect(mos_shell_powering_off() && host_home_calls == 1,
                    "touches while asleep do not postpone power-off; the app is closed");
    fails += expect(find_control(lv_layer_sys(), &lv_label_class, "Powered off") != NULL, "off page replaces sleep page");
    shot("power-off");
    mos_side_key(MOS_HAL_KEY_POWER);
    mos_screen_wake();
    fails += expect(mos_screen_asleep(), "keys cannot leave the off page");
    return fails;
}

extern int host_light_wake, host_light_sleeps, host_light_reports;
extern uint32_t host_light_ms;
extern bool host_radio_on;

/* As power_wait, but each light sleep moves the clock by what it slept. */
static void power_light_wait(uint32_t minutes) {
    const uint32_t end = side_time + minutes * 60000u;
    while ((int32_t)(end - side_time) > 0) {
        const int before = host_light_sleeps;
        side_time += 1001;
        mos_shell_power_poll();
        if (host_light_sleeps != before) side_time += host_light_ms;
    }
}

static int power_light_selftest(void) {
    side_time = lv_tick_get();
    lv_tick_set_cb(side_tick);
    mos_home_refresh();
    int fails = 0;
    host_light_wake = MOS_HAL_WAKE_TIMER;
    power_light_wait(4);
    fails += expect(host_light_sleeps == 0, "no light sleep while the screen is on");
    mos_screen_sleep();
    host_radio_on = true;
    power_light_wait(3);
    fails += expect(host_light_sleeps == 0, "no light sleep until the radio has stopped");
    host_radio_on = false;
    host_sleep_drawn = false;
    power_light_wait(1);
    fails += expect(host_light_sleeps == 0, "no light sleep before the page is drawn");
    host_sleep_drawn = true;
    host_bt_playing = true;
    power_light_wait(5);
    fails += expect(host_light_sleeps == 0, "no light sleep during playback");
    host_bt_playing = false;
    host_external_power = true;
    power_light_wait(5);
    fails += expect(host_light_sleeps == 0, "no light sleep on USB power");
    host_external_power = false;
    power_light_wait(4);
    fails += expect(host_light_sleeps >= 2 && host_light_ms == 60000, "an unused device sleeps in 60 s slices");
    host_battery_mv = 3250;
    int before = host_light_sleeps;
    side_time += 1001; mos_shell_power_poll();
    side_time += 1001; mos_shell_power_poll();
    fails += expect(host_light_sleeps - before <= 1 && !mos_shell_powering_off(), "a low reading is checked awake");
    host_battery_mv = 3900;
    power_light_wait(1);
    host_light_wake = MOS_HAL_WAKE_KEY;
    for (before = host_light_sleeps; host_light_sleeps == before;) { side_time += 1001; mos_shell_power_poll(); }
    before = host_light_sleeps;
    side_time += 1001; mos_shell_power_poll();
    fails += expect(host_light_sleeps == before, "a key wake stays awake to read the key");
    host_power_held_ms = 1500;
    for (int i = 0; i < 5; ++i) { side_time += 1001; mos_shell_power_poll(); }
    fails += expect(host_light_sleeps == before, "a held power key is not slept through");
    host_power_held_ms = 0;
    host_light_wake = MOS_HAL_WAKE_TIMER;
    const int reports = host_light_reports;
    mos_screen_wake();
    power_light_wait(1);
    fails += expect(!host_wifi_paused && host_light_reports == reports + 1, "waking resumes Wi-Fi and reports the sleep");
    mos_screen_sleep();
    power_light_wait(28);
    fails += expect(!mos_shell_powering_off(), "light sleep lasts longer than 10 minutes");
    power_light_wait(4);
    fails += expect(mos_shell_powering_off(), "powers off after 30 minutes of light sleep");
    return fails;
}

static int power_battery_selftest(void) {
    side_time = lv_tick_get();
    lv_tick_set_cb(side_tick);
    mos_home_refresh();
    int fails = 0;
    host_awake_requested = true; /* an app that never lets the device sleep */
    host_battery_mv = 3400;
    host_battery_percent = 5;
    power_wait(1);
    shot("battery-low");
    fails += expect(!mos_shell_powering_off(), "a low battery only warns");
    host_battery_mv = 3290;
    side_time += 10001; /* two low readings; three are needed */
    mos_shell_power_poll();
    side_time += 2001;
    mos_shell_power_poll();
    host_battery_mv = 3400;
    power_wait(1);
    fails += expect(!mos_shell_powering_off(), "a short voltage dip does not power off");
    host_battery_mv = 0;
    power_wait(5);
    fails += expect(!mos_shell_powering_off(), "an unknown voltage does not power off");
    host_battery_mv = 3050;
    host_external_power = true;
    power_wait(5);
    fails += expect(!mos_shell_powering_off(), "charging an empty battery keeps running");
    host_external_power = false;
    host_firmware.busy = true;
    power_wait(1);
    fails += expect(!mos_shell_powering_off(), "a firmware write finishes first");
    host_firmware.busy = false;
    host_sleep_drawn = false;
    for (int i = 0; i < 60 && !mos_shell_powering_off(); ++i) { side_time += 1001; mos_shell_power_poll(); }
    fails += expect(mos_shell_powering_off() && host_cutoffs == 0, "an empty battery powers off although an app stays awake");
    fails += expect(find_control(lv_layer_sys(), &lv_label_class, "Battery empty") != NULL, "battery page is shown");
    shot("battery-empty");
    host_sleep_drawn = true;
    mos_shell_power_poll();
    fails += expect(host_cutoffs == 1 && host_poweroffs == 0, "the cell is disconnected");
    return fails;
}

static int power_hold_selftest(void) {
    side_time = lv_tick_get();
    lv_tick_set_cb(side_tick);
    mos_home_refresh();
    int fails = 0;
    host_firmware.busy = true;
    host_power_held_ms = 3500;
    mos_shell_power_poll();
    fails += expect(!mos_shell_powering_off(), "holding the key cannot interrupt a firmware write");
    host_firmware.busy = false;
    mos_shell_power_poll();
    fails += expect(!mos_shell_powering_off(), "a refused hold needs a new press");
    host_power_held_ms = 0;
    mos_shell_power_poll();
    host_power_held_ms = 2900;
    mos_shell_power_poll();
    fails += expect(!mos_shell_powering_off(), "a shorter press does not power off");
    host_power_held_ms = 3100;
    host_sleep_drawn = false;
    host_drained = false;
    mos_shell_power_poll();
    mos_shell_power_poll();
    fails += expect(mos_shell_powering_off() && host_poweroffs == 0, "power stays on until the page is drawn");
    host_sleep_drawn = true;
    mos_shell_power_poll();
    fails += expect(host_poweroffs == 0, "power stays on until app workers finish");
    host_drained = true;
    mos_shell_power_poll();
    fails += expect(host_poweroffs == 1, "power is cut");
    return fails;
}

/* Press the on-screen key labelled `text` on the keyboard's current page. */
static bool kb_press(lv_obj_t* kb, const char* text) {
    for (uint32_t id = 0; id < 64; ++id) {
        const char* t = lv_buttonmatrix_get_button_text(kb, id);
        if (!t) break;
        if (strcmp(t, text) != 0) continue;
        lv_buttonmatrix_set_selected_button(kb, id);
        lv_obj_send_event(kb, LV_EVENT_VALUE_CHANGED, &id);
        return true;
    }
    return false;
}

extern mos_audio_bt_list_t host_bt;
extern bool host_bt_manual, host_bt_mode_stuck, host_bt_playing;
extern int host_bt_scans, host_bt_connects;
extern char host_bt_address[13];
int host_audio_route_now(void);

static void bt_found(int i, const char* address, const char* name) {
    snprintf(host_bt.devices[i].address, sizeof(host_bt.devices[i].address), "%s", address);
    snprintf(host_bt.devices[i].name, sizeof(host_bt.devices[i].name), "%s", name);
    host_bt.count = i + 1;
    ++host_bt.revision;
}

static int bluetooth_selftest(void) {
    wifi_time = lv_tick_get();
    lv_tick_set_cb(wifi_tick);
    host_bt_manual = true;
    mos_settings_show(true);
    lv_obj_t* scr = lv_screen_active();
    int fails = 0;

    fails += expect(click_label(scr, "Bluetooth") && mos_bluetooth_visible() &&
                    host_audio_route_now() == MOS_AUDIO_CHIP_ROUTE_BT,
                    "Bluetooth opens the page and turns the radio on");
    wifi_advance(800);
    fails += expect(host_bt_scans == 1 && find_control(scr, &lv_label_class, "Searching..."),
                    "one search starts by itself");
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(!mos_shell_shade_visible(), "no shade over the page");
    bt_found(0, "363154329632", "WH-1000XM4");
    bt_found(1, "AABBCCDDEEFF", "");
    wifi_advance(800);
    fails += expect(find_control(scr, &lv_label_class, "WH-1000XM4") &&
                    find_control(scr, &lv_label_class, "Unnamed device") &&
                    find_control(scr, &lv_label_class, "AA:BB:CC:DD:EE:FF") &&
                    !find_control(scr, &lv_label_class, "More devices"),
                    "devices appear while searching");
    host_bt.state = MOS_AUDIO_BT_IDLE;
    ++host_bt.revision;
    wifi_advance(800);
    shot("bluetooth-list");

    fails += expect(click_label(scr, "Unnamed device") && !strcmp(host_bt_address, "AABBCCDDEEFF") &&
                    find_control(scr, &lv_label_class, "Connecting..."), "a tap connects to that row");
    fails += expect(click_label(scr, "WH-1000XM4") && host_bt_connects == 1,
                    "a second tap waits for the first");
    host_bt.state = MOS_AUDIO_BT_CONNECT_FAILED;
    ++host_bt.revision;
    click_label(scr, "WH-1000XM4"); /* clears the busy text and retries */
    fails += expect(host_bt_connects == 2, "a failed connect can be retried");
    host_bt.state = MOS_AUDIO_BT_CONNECT_FAILED;
    ++host_bt.revision;
    wifi_advance(800);
    fails += expect(find_control(scr, &lv_label_class,
                    "Could not connect. Check pairing mode and tap again.") != NULL, "failure is explained");
    click_label(scr, "WH-1000XM4");
    host_bt.state = MOS_AUDIO_BT_IDLE;
    host_bt.connected = true;
    snprintf(host_bt.device, sizeof(host_bt.device), "WH-1000XM4");
    ++host_bt.revision;
    wifi_advance(800);
    fails += expect(find_control(scr, &lv_label_class, "Connected to WH-1000XM4") &&
                    find_control(scr, &lv_label_class, "36:31:54:32:96:32  /  Connected"),
                    "success names the device and marks its row");
    shot("bluetooth-connected");
    /* Still on the same visit: a tap on Search must work when connected. */
    int scans = host_bt_scans;
    click_label(scr, "Search");
    wifi_advance(800);
    fails += expect(host_bt_scans == scans + 1, "Search still works while connected");
    host_bt.state = MOS_AUDIO_BT_IDLE;
    /* Settings underneath has its own Done; the page is the last child. */
    const bool done = click_label(lv_obj_get_child(scr, -1), "Done");
    sim_display_pump();
    fails += expect(done && !mos_bluetooth_visible() &&
                    host_audio_route_now() == MOS_AUDIO_CHIP_ROUTE_BT &&
                    find_control(scr, &lv_label_class, "Connected"), "leaving keeps the headphones");

    scans = host_bt_scans;
    mos_bluetooth_open();
    wifi_advance(800);
    fails += expect(host_bt_scans == scans, "a working connection is not disturbed");
    click_label(scr, "Search");
    wifi_advance(800);
    fails += expect(host_bt_scans == scans + 1, "Search works on a later visit");
    for (int i = 0; i < 16; ++i) {
        char address[13], name[16];
        snprintf(address, sizeof(address), "0000000000%02X", i);
        snprintf(name, sizeof(name), "Device %d", i + 1);
        bt_found(i, address, name);
    }
    host_bt.state = MOS_AUDIO_BT_IDLE;
    host_bt.connected = false;
    wifi_advance(800);
    fails += expect(find_control(scr, &lv_label_class, "Device 8") &&
                    !find_control(scr, &lv_label_class, "Device 9"), "eight rows fit");
    shot("bluetooth-full");
    fails += expect(click_label(scr, "More devices") && find_control(scr, &lv_label_class, "Device 16"),
                    "More shows the rest");
    fails += expect(click_label(scr, "Device 16") && !strcmp(host_bt_address, "00000000000F"),
                    "second page rows connect to the right device");
    host_bt.state = MOS_AUDIO_BT_IDLE;
    mos_bluetooth_close();

    /* From the speaker: playing music is left alone, and leaving goes back. */
    mos_audio_route(MOS_AUDIO_CHIP_ROUTE_LOCAL);
    host_bt_playing = true;
    scans = host_bt_scans;
    mos_bluetooth_open();
    wifi_advance(800);
    fails += expect(host_bt_scans == scans && host_audio_route_now() == MOS_AUDIO_CHIP_ROUTE_LOCAL,
                    "opening the page does not cut off playback");
    host_bt_mode_stuck = true;
    click_label(scr, "Search");
    wifi_advance(800);
    fails += expect(host_bt_scans == scans, "no scan before the mode is confirmed");
    wifi_advance(9000);
    fails += expect(find_control(scr, &lv_label_class, "Could not turn on Bluetooth. Try again.") != NULL,
                    "a stuck mode change is reported");
    host_bt_mode_stuck = false;
    click_label(scr, "Search");
    wifi_advance(800);
    fails += expect(host_bt_scans == scans + 1, "retry after a stuck mode change");
    fails += expect(mos_bluetooth_close() && !mos_bluetooth_visible() && host_audio_route_now() == MOS_AUDIO_CHIP_ROUTE_LOCAL,
                    "leaving with nothing connected returns sound to the speaker");
    host_bt_manual = host_bt_playing = false;
    printf("bluetooth selftest: %s\n", fails ? "FAILED" : "ok");
    return fails;
}

static int wifi_selftest(void) {
    wifi_time = lv_tick_get();
    lv_tick_set_cb(wifi_tick);
    host_wifi_reset();
    mos_settings_show(true);
    lv_obj_t* scr = lv_screen_active();
    int fails = expect(click_label(scr, "Display") &&
                       mos_shell_shade_kind() == MOS_SHELL_SHADE_CONTROLS, "Display opens controls");
    fails += expect(click_label(lv_layer_top(), "+") && host_light_matches(70, 30),
                    "brightness updates the HAL and saved setting");
    lv_obj_t* warm = find_control(lv_layer_top(), &lv_label_class, "Warmth");
    fails += expect(warm && click_label(lv_obj_get_parent(warm), "-") && host_light_matches(70, 20),
                    "warmth adjusts independently");
    host_fail_next_light_write();
    fails += expect(click_label(lv_layer_top(), "+") && host_light_matches(70, 20),
                    "failed brightness write leaves the lamp and settings unchanged");
    fails += expect(click_label(lv_layer_top(), "Retry") && host_light_matches(70, 20),
                    "retry reapplies only the last accepted levels");
    mos_shell_shade_hide_now();
    click_label(scr, "Display");
    fails += expect(host_light_matches(70, 20), "light levels survive reopening");
    fails += expect(click_label(lv_layer_top(), "Turn off") && host_light_matches(0, 20),
                    "frontlight off preserves warmth");
    mos_shell_shade_hide_now();
    host_fail_next_light_write();
    mos_shell_shade_init();
    fails += expect(click_label(scr, "Display") && host_light_matches(0, 20),
                    "Display shortcut leaves the lamp off after reinitialization");
    fails += expect(click_label(lv_layer_top(), "Retry") && host_light_matches(0, 20),
                    "failed startup restore can be retried while the lamp is off");
    fails += expect(click_label(lv_layer_top(), "Turn on") && host_light_matches(70, 20),
                    "frontlight restores the last nonzero level");
    fails += expect(click_label(lv_layer_top(), "Bluetooth audio") &&
                    find_control(lv_layer_top(), &lv_label_class, "Test headphones"),
                    "Bluetooth audio shows the connected device");
    fails += expect(click_label(lv_layer_top(), "Bluetooth audio") &&
                    find_control(lv_layer_top(), &lv_label_class, "Off  /  Speaker"),
                    "Bluetooth audio switches back to speaker");
    fails += expect(click_label(lv_layer_top(), "Wi-Fi") && mos_wifi_visible() &&
                    !mos_shell_shade_visible(), "unsaved network opens setup from controls");
    if (fails) return fails;

    /* The page opens on the scan list, not on the form. */
    wifi_advance(500);
    fails += expect(find_control(scr, &lv_label_class, "MosHome") &&
                    find_control(scr, &lv_label_class, "Cafe Guest") &&
                    find_control(scr, &lv_label_class, "WPA2") &&
                    !find_control(scr, &lv_label_class, "Searching for networks..."),
                    "list shows the scanned networks");
    fails += expect(host_wifi_scans() == 1, "opening the page starts one scan");
    shot("wifi-list");

    /* An open network cannot be joined: the row explains instead of opening a
     * form that would fail. */
    fails += expect(click_label(scr, "Cafe Guest") &&
                    find_control(scr, &lv_label_class,
                                 "Cafe Guest is open. mOS needs WPA2 or WPA3.") &&
                    !find_control(scr, &lv_keyboard_class, NULL),
                    "open network is refused with a message");

    /* Choosing a secured network fills the name and asks for the password. */
    fails += expect(click_label(scr, "MosHome") &&
                    find_control(scr, &lv_label_class, "MosHome") &&
                    find_control(scr, &lv_keyboard_class, NULL),
                    "tapping a WPA2 network opens the password form");
    lv_obj_t* kb = find_control(scr, &lv_keyboard_class, NULL);
    if (!kb) return fails + 1;
    lv_obj_t* pass = lv_keyboard_get_textarea(kb);
    fails += expect(pass != NULL && lv_textarea_get_password_mode(pass) &&
                    lv_textarea_get_password_show_time(pass) == 0, "password is masked immediately");

    /* The shared keyboard: shift types one capital, then lower case; the
     * digit and extra-symbol pages reach every ASCII symbol a password needs. */
    lv_textarea_set_text(pass, "");
    fails += expect(kb_press(kb, "ABC") && kb_press(kb, "H") && kb_press(kb, "i"),
                    "shift types one capital, then lower case");
    shot("keyboard-lower");
    fails += expect(kb_press(kb, "123") && kb_press(kb, "1"), "123 page types digits");
    shot("keyboard-digits");
    fails += expect(kb_press(kb, "#+=") && kb_press(kb, "~") && kb_press(kb, "\\"),
                    "#+= page types the remaining symbols");
    shot("keyboard-more");
    fails += expect(kb_press(kb, "123") && kb_press(kb, "abc") && kb_press(kb, "q"),
                    "abc returns to letters");
    fails += expect(strcmp(lv_textarea_get_text(pass), "Hi1~\\q") == 0, "typed text matches the keys");
    {
        uint32_t lit = LV_BUTTONMATRIX_BUTTON_NONE;
        fails += expect(mos_keyboard_lit_key(kb, &lit) &&
                            strcmp(lv_buttonmatrix_get_button_text(kb, lit), "q") == 0,
                        "the typed key stays dark after the tap");
        shot("keyboard-typed");
        wifi_advance(600);
        fails += expect(!mos_keyboard_lit_key(kb, NULL), "the dark key clears once typing pauses");
    }
    fails += expect(!kb_press(kb, "1#") && !kb_press(kb, LV_SYMBOL_LEFT), "no stock mode or arrow keys");
    kb_press(kb, "ABC");
    shot("keyboard-upper");
    kb_press(kb, "abc");
    lv_textarea_set_text(pass, "short");
    click_label(scr, "Save and join");
    fails += expect(host_wifi_joins() == 0, "short password rejected before joining");
    lv_textarea_set_text(pass, "test-only");
    shot("wifi-setup");
    click_label(scr, "Save and join");
    fails += expect(host_wifi_joins() == 1 && mos_wifi_connected() &&
                    !lv_textarea_get_text(pass)[0], "join succeeds and clears password");

    fails += expect(find_control(scr, &lv_label_class, "Joining updates the saved password.") &&
                    !find_control(scr, &lv_label_class, "test-only"), "replacement notice keeps password private");
    fails += expect(click_label(scr, "Networks") &&
                    find_control(scr, &lv_label_class, "Connected to MosHome") &&
                    !find_control(scr, &lv_keyboard_class, NULL),
                    "Networks shows the list and the connected network");
    fails += expect(find_control(scr, &lv_label_class, "WPA2  /  Saved") &&
                    click_label(scr, "MosHome") && host_wifi_joins() == 2 &&
                    !find_control(scr, &lv_keyboard_class, NULL), "saved row bypasses form");
    fails += expect(click_label(scr, "Neighbour") &&
                    find_control(scr, &lv_label_class, "Joining replaces Oldest") &&
                    click_label(scr, "Networks"), "fifth network names eviction");
    extern bool host_wifi_save_failed;
    host_wifi_save_failed = true;
    fails += expect(click_label(scr, "Saved") &&
                    find_control(scr, &lv_label_class, "Connected, but could not save network.") &&
                    find_control(scr, &lv_label_class, "Disconnect"), "save failure is visible");
    host_wifi_save_failed = false;
    fails += expect(click_label(scr, "Disconnect") && !mos_wifi_connected() &&
                    find_control(scr, &lv_label_class, "MosHome"), "disconnect keeps saved names");
    shot("wifi-saved");
    fails += expect(click_label(scr, "Forget") && !mos_wifi_connected() &&
                    click_label(scr, "Networks") && !find_control(scr, &lv_label_class, "WPA2  /  Saved"),
                    "forget removes the selected saved row");
    int scans = host_wifi_scans();
    fails += expect(click_label(scr, "Search again") && host_wifi_scans() == scans + 1,
                    "Search again starts another scan");
    wifi_advance(500);
    fails += expect(click_label(scr, "Enter manually") &&
                    find_control(scr, &lv_keyboard_class, NULL) &&
                    !find_control(scr, &lv_label_class, "MosHome"),
                    "manual entry opens an empty form");
    kb = find_control(scr, &lv_keyboard_class, NULL);
    if (!kb) return fails + 1;
    lv_textarea_set_text(lv_keyboard_get_textarea(kb), "test-only");
    fails += expect(click_label(scr, "Networks") && click_label(scr, "Enter manually") &&
                    !lv_textarea_get_text(lv_keyboard_get_textarea(kb))[0],
                    "leaving the form clears an unsent password");
    lv_obj_send_event(kb, LV_EVENT_CANCEL, NULL);
    fails += expect(!mos_wifi_visible(), "keyboard cancel dismisses the page");
    return fails;
}

static int firmware_selftest(void) {
    wifi_time = lv_tick_get();
    lv_tick_set_cb(wifi_tick);
    extern mos_firmware_status_t host_firmware;
    extern int host_firmware_requests;
    extern mos_firmware_action_t host_firmware_action;
    extern char host_firmware_source[96];
    host_firmware.enabled = true;
    mos_home_show(false);
    mos_settings_show(true);
    lv_obj_t* scr = lv_screen_active();
    int fails = 0;
    fails += expect(click_label_pump(scr, "Firmwares"), "firmware settings entry");
    fails += expect(click_label_pump(scr, "Install from SD") &&
                    click_label_pump(scr, "reader.bin"), "choose SD firmware source");
    fails += expect(host_firmware_requests == 0 && find_control(scr, &lv_label_class, "Continue"),
                    "install waits for explicit confirmation");
    fails += expect(click_label_pump(scr, "Cancel") && host_firmware_requests == 0,
                    "cancel does not write flash");
    fails += expect(click_label_pump(scr, "Install from SD") &&
                    click_label_pump(scr, "reader.bin") && click_label_pump(scr, "Continue"),
                    "confirm firmware installation");
    fails += expect(host_firmware_requests == 1 && host_firmware_action == MOS_FIRMWARE_INSTALL &&
                    !strcmp(host_firmware_source, "reader.bin") &&
                    !find_control(scr, &lv_label_class, "Install from SD"), "busy hides write actions");
    snprintf(host_firmware.stage, sizeof(host_firmware.stage), "Writing firmware");
    host_firmware.completed = 2097152;
    host_firmware.total = 4194304;
    host_firmware.percent = 50;
    mos_settings_refresh();
    lv_obj_t* progress_bar = find_control(scr, &lv_bar_class, NULL);
    fails += expect(progress_bar && lv_bar_get_value(progress_bar) == 50 &&
                    find_control(scr, &lv_label_class, "Writing firmware") &&
                    find_control(scr, &lv_label_class, "50%"),
                    "busy firmware shows stage and overall percentage");
    host_firmware.percent = 55;
    extern int host_full_refresh_requests;
    extern mos_hal_refresh_t host_last_refresh;
    int full_before_progress = host_full_refresh_requests;
    host_firmware.completed = 0;
    snprintf(host_firmware.stage, sizeof(host_firmware.stage), "Verifying flash image");
    wifi_advance(3100);
    fails += expect(find_control(scr, &lv_bar_class, NULL) == progress_bar &&
                    lv_bar_get_value(progress_bar) == 55 &&
                    find_control(scr, &lv_label_class, "55%") &&
                    find_control(scr, &lv_label_class, "Verifying flash image"),
                    "stage changes update the same widgets without resetting the overall bar");
    fails += expect(host_full_refresh_requests == full_before_progress && host_last_refresh == MOS_HAL_REFRESH_FAST,
                    "progress updates request fast refresh without a full-screen rebuild");
    char progress_frame[512];
    snprintf(progress_frame, sizeof(progress_frame), "%s/firmware-progress.png", s_out);
    fails += expect(sim_display_snapshot(progress_frame), "firmware progress renders to a 1-bit frame");
    host_firmware.busy = false;
    host_firmware.installed = true;
    host_firmware.size = 5000000;
    snprintf(host_firmware.name, sizeof(host_firmware.name), "CrossPoint");
    snprintf(host_firmware.id, sizeof(host_firmware.id), "crosspoint");
    snprintf(host_firmware.version, sizeof(host_firmware.version), "test");
    snprintf(host_firmware.source, sizeof(host_firmware.source), "reader.bin");
    snprintf(host_firmware.message, sizeof(host_firmware.message), "Firmware ready. Saved data kept.");
    host_firmware.slot = 0x590000;
    mos_settings_refresh();
    char firmware_frame[512];
    snprintf(firmware_frame, sizeof(firmware_frame), "%s/firmware-settings.png", s_out);
    fails += expect(sim_display_snapshot(firmware_frame), "firmware settings renders to a 1-bit frame");
    fails += expect(click_label_pump(scr, "Start firmware") && host_firmware_requests == 1 &&
                    click_label_pump(scr, "Continue") && host_firmware_action == MOS_FIRMWARE_LAUNCH,
                    "launch requires confirmation and selects launch operation");
    host_firmware.busy = false;
    mos_settings_refresh();
    fails += expect(click_label_pump(scr, "Update mOS from SD") &&
                    click_label_pump(scr, "mos.bin") && click_label_pump(scr, "Continue") &&
                    host_firmware_action == MOS_FIRMWARE_UPDATE_HOST && !strcmp(host_firmware_source,"mos.bin"),
                    "host update uses separate update operation");
    host_firmware.busy = false;
    host_firmware.installed = false;
    host_firmware.pending = true;
    mos_settings_refresh();
    fails += expect(!find_control(scr, &lv_label_class, "Start firmware") &&
                    click_label_pump(scr, "Retry reinstall") && click_label_pump(scr, "Continue") &&
                    host_firmware_action == MOS_FIRMWARE_RESTORE, "pending firmware offers retry and cannot boot");
    host_firmware.busy = false;
    host_firmware.pending = false;
    host_firmware.installed = true;
    mos_settings_refresh();
    fails += expect(click_label_pump(scr, "Remove (keep data)") && click_label_pump(scr, "Continue") &&
                    host_firmware_action == MOS_FIRMWARE_REMOVE, "remove keeps data and requires confirmation");
    host_firmware.busy = false;
    mos_settings_show(false);
    mos_home_show(true);
    lv_obj_t* firmware_label = find_control(scr, &lv_label_class, "CrossPoint");
    lv_obj_t* firmware_icon = firmware_label ? find_control(lv_obj_get_parent(firmware_label), &lv_image_class, NULL) : NULL;
    fails += expect(firmware_label && firmware_icon &&
                    lv_image_get_src(firmware_icon) == mos_icon_for_firmware("crosspoint") &&
                    !find_control(scr, &lv_label_class, "CrossPoint [FW]"),
                    "firmware card uses CrossPoint brand artwork and plain name");
    snprintf(firmware_frame, sizeof(firmware_frame), "%s/firmware-home.png", s_out);
    fails += expect(sim_display_snapshot(firmware_frame), "firmware Home card renders to a 1-bit frame");
    wifi_advance(500); /* establish idle before a launch that can fail between polls */
    const int requests = host_firmware_requests;
    fails += expect(click_label_pump(scr, "CrossPoint") && host_firmware_action == MOS_FIRMWARE_LAUNCH &&
                    host_firmware_requests == requests + 1 &&
                    !find_control(scr, &lv_label_class, "Continue"),
                    "Home firmware tap launches directly without confirmation");
    fails += expect(click_label_pump(scr, "CrossPoint") && host_firmware_requests == requests + 1,
                    "repeated Home tap dispatches only one switch");
    wifi_advance(6000);
    fails += expect(find_control(lv_layer_top(), &lv_label_class, "Opening CrossPoint..."),
                    "opening message stays visible beyond normal toast timeout");
    mos_ui_toast("Background notification");
    fails += expect(find_control(lv_layer_top(), &lv_label_class, "Opening CrossPoint...") &&
                    !find_control(lv_layer_top(), &lv_label_class, "Background notification"),
                    "background toast cannot replace switch feedback");
    host_firmware.busy = false;
    snprintf(host_firmware.message, sizeof(host_firmware.message), "Firmware could not start. Check or reinstall its image.");
    wifi_advance(500);
    fails += expect(find_control(lv_layer_top(), &lv_label_class, host_firmware.message) &&
                    !mos_settings_visible(), "failed direct switch stays on Home with its error visible");
    wifi_advance(3000);
    fails += expect(!find_control(lv_layer_top(), &lv_label_class, host_firmware.message),
                    "failure releases held opening message and restores normal toast lifetime");
    host_firmware.busy = true;
    fails += expect(click_label_pump(scr, "CrossPoint") && host_firmware_requests == requests + 1,
                    "busy firmware blocks a new Home switch");
    host_firmware.busy = false;
    host_firmware.pending = true;
    fails += expect(click_label_pump(scr, "CrossPoint") && host_firmware_requests == requests + 1,
                    "stale firmware card cannot launch a pending image");
    host_firmware.pending = false;
    extern bool host_firmware_refuse_start;
    host_firmware_refuse_start = true;
    fails += expect(click_label_pump(scr, "CrossPoint") && host_firmware_requests == requests + 1 &&
                    find_control(lv_layer_top(), &lv_label_class, host_firmware.message),
                    "refused shutdown or launch reports the service error without confirmation");
    host_firmware_refuse_start = false;
    host_firmware.busy = false;
    wifi_advance(500);
    fails += expect(click_label_pump(scr, "CrossPoint") && host_firmware_requests == requests + 2,
                    "Home can retry after a failed switch");
    host_firmware.busy = false;
    snprintf(host_firmware.message, sizeof(host_firmware.message), "Fast launch failure");
    wifi_advance(500);
    fails += expect(find_control(lv_layer_top(), &lv_label_class, "Fast launch failure"),
                    "switch failure is shown even when busy starts and ends between polls");
    host_firmware.enabled = false;
    snprintf(host_firmware.message, sizeof(host_firmware.message), "Firmware journal unreadable. Flash writes disabled.");
    mos_settings_show(true);
    fails += expect(click_label_pump(scr, "Firmwares") &&
                    find_control(scr, &lv_label_class, host_firmware.message) &&
                    !find_control(scr, &lv_label_class, "Install from SD"),
                    "unavailable host keeps its error visible and offers no flash actions");
    printf("firmware UI selftest: %s\n", fails ? "FAILED" : "ok");
    return fails;
}

static int branding_selftest(void) {
    lv_obj_t* scr = lv_screen_active();
    int fails = 0;

    host_preview_set_apps(3);
    mos_home_refresh();
    mos_home_show(true);
    fails += expect(find_control(scr, &lv_label_class, "mReader") != NULL,
                    "Home shows the built-in reader as mReader");
    fails += expect(!find_control(scr, &lv_label_class, "Reader"),
                    "Home no longer labels the built-in reader Reader");

    host_preview_set_reader(false);
    mos_home_set_variant(1);
    fails += expect(find_control(scr, &lv_label_class,
                                 "Nothing open yet \xe2\x80\xa2 start a book in mReader") != NULL,
                    "the empty reading card points at mReader");
    mos_home_set_variant(0);
    mos_home_show(false);

    mos_settings_show(true);
    fails += expect(find_control(scr, &lv_label_class, "mReader") != NULL,
                    "Settings shows the built-in reader as mReader");
    fails += expect(!find_control(scr, &lv_label_class, "Reader"),
                    "Settings no longer labels the built-in reader Reader");
    printf("branding selftest: %s\n", fails ? "FAILED" : "ok");
    return fails;
}

static int addapp_selftest(void) {
    lv_obj_t* scr = lv_screen_active();
    int fails = 0;
    wifi_time = lv_tick_get();
    lv_tick_set_cb(wifi_tick);
    host_preview_reset_apps_state();
    host_addapp_reset();
    host_preview_set_apps(3);
    mos_home_refresh();
    mos_home_show(true);

    fails += expect(find_control(scr, &lv_label_class, "Add app") != NULL,
                    "Home shows the + Add app tile");
    fails += expect(click_label_pump(scr, "Add app") && mos_addapp_visible(),
                    "Add app tile opens the picker");
    fails += expect(find_control(scr, &lv_label_class,
                                 "From the SD catalog or your PC's update server.") != NULL,
                    "picker explains the local catalog folder");
    fails += expect(find_control(scr, &lv_label_class, "Check for updates") != NULL,
                    "picker offers Check for updates");
    fails += expect(find_control(scr, &lv_label_class, "Calendar") &&
                        find_control(scr, &lv_label_class, "Calculator") &&
                        find_control(scr, &lv_label_class, "Timer"),
                    "picker lists the local packages");
    fails += expect(find_control(scr, &lv_label_class, "Install") != NULL,
                    "uninstalled app offers Install");
    fails += expect(find_control(scr, &lv_label_class, "Update") != NULL,
                    "installed app with a newer package offers Update");
    shot("addapp");

    /* A drag must find a scroll area wherever it starts in the list: LVGL
     * starts scrolling from the clickable object under the finger and walks
     * up to the first scrollable parent. Point: the gap between rows 1 and 2
     * (list top 300 + status bar 44 + row 136 + 6). */
    {
        lv_point_t gap = {.x = 342, .y = 44 + 300 + 136 + 6};
        lv_obj_t* hit = lv_indev_search_obj(lv_screen_active(), &gap);
        lv_obj_t* scroller = hit;
        while (scroller && !lv_obj_has_flag(scroller, LV_OBJ_FLAG_SCROLLABLE))
            scroller = lv_obj_get_parent(scroller);
        fails += expect(scroller != NULL && lv_obj_get_y(scroller) == 300,
                        "a drag between rows scrolls the app list");
        fails += expect(scroller != NULL && lv_obj_get_scroll_bottom(scroller) <= 0,
                        "short list has no blank space to scroll into");
    }

    fails += expect(click_label_pump(scr, "Install") &&
                        host_addapp_calls() == 1 &&
                        host_addapp_busy() &&
                        strcmp(host_addapp_last_path(),
                               "metalio/e-ink/catalog/calendar.mospkg") == 0,
                    "Install starts the Calendar package");
    fails += expect(find_control(scr, &lv_label_class, "Installing Calendar...") != NULL &&
                        find_control(scr, &lv_label_class, "Installing...") != NULL,
                    "picker shows install progress");
    fails += expect(click_label_pump(scr, "Update") && host_addapp_calls() == 1,
                    "a second install is blocked while one runs");

    host_addapp_finish(true, NULL);
    wifi_advance(300);
    fails += expect(find_control(scr, &lv_label_class, "Installed Calendar.") != NULL &&
                        find_control(scr, &lv_label_class, "Installed") != NULL,
                    "successful install updates the row and status");
    shot("addapp-installed");

    fails += expect(click_label_pump(scr, "Update") &&
                        host_addapp_calls() == 2 &&
                        strcmp(host_addapp_last_path(),
                               "metalio/e-ink/catalog/calculator.mospkg") == 0,
                    "Update starts the Calculator package");
    host_addapp_finish(false, "Package file is damaged.");
    wifi_advance(300);
    fails += expect(find_control(scr, &lv_label_class,
                                 "Could not install Calculator. Package file is damaged.") != NULL &&
                        find_control(scr, &lv_label_class, "Update") != NULL,
                    "failed install keeps the Update action and shows the error");

    fails += expect(click_label_pump(scr, "Done") && !mos_addapp_visible(),
                    "Done closes the picker back to Home");
    fails += expect(find_control(scr, &lv_label_class, "Settings") != NULL,
                    "Home is visible after closing the picker");

    /* Settings > Software update page (host: no update server, nothing ready). */
    mos_swupdate_open();
    sim_display_pump();
    fails += expect(mos_swupdate_visible() &&
                        find_control(scr, &lv_label_class, "Software update") != NULL &&
                        find_control(scr, &lv_label_class, "This device") != NULL &&
                        find_control(scr, &lv_label_class, "mOS 2026-12-20 11:54") != NULL,
                    "Software update names the running build");
    fails += expect(find_control(scr, &lv_label_class, "Install update") == NULL,
                    "no Install button when no update is ready");
    shot("swupdate");
    wifi_time = lv_tick_get();
    lv_tick_set_cb(wifi_tick);
    mos_update_ui_init();
    fails += expect(click_label_pump(scr, "Check for updates") &&
                        find_control(scr, &lv_label_class, "Checking for updates...") != NULL,
                    "Check for updates shows that it is checking");
    wifi_advance(2000);
    fails += expect(find_control(scr, &lv_label_class, "Check for updates") != NULL &&
                        find_control(scr, &lv_label_class,
                                     "No update server found. Start tools/update-server.py on the PC.") != NULL,
                    "a finished check shows its result and the button comes back");
    fails += expect(click_label_pump(scr, "Done") && !mos_swupdate_visible(),
                    "Done closes Software update");

    /* After the restart the running build keeps the name it was installed under. */
    mos_svc_settings_set("update.fw_target", "5b40da71d481 mOS-20261220-1154+B2-20261220");
    mos_swupdate_boot_report();
    mos_swupdate_open();
    sim_display_pump();
    fails += expect(find_control(scr, &lv_label_class, "mOS 2026-12-20 11:54 (B2-20261220)") != NULL,
                    "the running build shows the name it was installed under");
    mos_swupdate_close();
    sim_display_pump();
    {
        extern bool host_rollback_notice;
        host_rollback_notice = true;
        /* The bad build overwrote the running name on its own start; the name
         * saved when the install began comes back with the old build. */
        mos_svc_settings_set("update.fw_previous", "5b40da71d481 mOS-20261220-1154+prev-build");
        mos_svc_settings_set("update.fw_running", "aaaabbbbcccc mOS-20261221-0900+bad-build");
        mos_svc_settings_set("update.fw_target", "aaaabbbbcccc mOS-20261221-0900+bad-build");
        mos_swupdate_boot_report();
        fails += expect(find_control(lv_layer_top(), &lv_label_class,
                                     "The new mOS kept restarting, so mOS 2026-12-20 11:54 "
                                     "(prev-build) was put back.") != NULL,
                        "after a rollback the start-up message says the previous mOS is back");
        sim_display_pump();
    }

    /* Install flow: confirm, a failed attempt, then a run to the hand-off. */
    {
        extern bool host_update_fw_ready;
        extern mos_firmware_status_t host_firmware;
        extern mos_firmware_action_t host_firmware_action;
        extern char host_firmware_source[96];
        host_update_fw_ready = true;
        host_firmware.enabled = true;
        host_firmware.busy = false;
        mos_swupdate_open();
        sim_display_pump();
        fails += expect(find_control(scr, &lv_label_class,
                                     "mOS 2026-12-21 09:00 (hl-20261221) is ready to install.") != NULL,
                        "a waiting build is named in plain dates, with its build name");
        shot("swupdate-ready");
        fails += expect(click_label_pump(scr, "Install update") &&
                            find_control(scr, &lv_label_class, "Install mOS update?") != NULL,
                        "Install update asks first");
        shot("swupdate-confirm");
        fails += expect(click_label_pump(scr, "Install now") &&
                            host_firmware_action == MOS_FIRMWARE_UPDATE_HOST &&
                            strcmp(host_firmware_source, "mos-wifi-aaaabbbbcccc.bin") == 0 &&
                            find_control(scr, &lv_label_class, "Updating mOS") != NULL,
                        "Install now starts the verified mOS update with the downloaded file");
        host_firmware.percent = 40;
        snprintf(host_firmware.stage, sizeof(host_firmware.stage), "Saving recovery copy");
        wifi_advance(600);
        fails += expect(find_control(scr, &lv_label_class, "40%") != NULL &&
                            find_control(scr, &lv_label_class, "Saving recovery copy") != NULL,
                        "progress shows percent and stage");
        shot("swupdate-progress");
        mos_swupdate_close();
        fails += expect(mos_swupdate_visible(), "the page cannot be closed while installing");
        host_firmware.busy = false;
        snprintf(host_firmware.message, sizeof(host_firmware.message),
                 "Could not save the mOS image to SD. Current mOS kept.");
        wifi_advance(600);
        fails += expect(find_control(scr, &lv_label_class, "Update not installed") != NULL &&
                            find_control(scr, &lv_label_class,
                                         "Could not save the mOS image to SD. Current mOS kept.") != NULL,
                        "a failed install explains itself");
        fails += expect(click_label_pump(scr, "Back") &&
                            click_label_pump(scr, "Install update") &&
                            click_label_pump(scr, "Install now"),
                        "the install can be retried");
        host_firmware.percent = 99;
        snprintf(host_firmware.stage, sizeof(host_firmware.stage), "%s", MOS_FIRMWARE_STAGE_HANDOFF);
        wifi_advance(600);
        fails += expect(find_control(scr, &lv_label_class, "Installing mOS") != NULL &&
                            find_control(scr, &lv_label_class, "Do not turn off the device.") != NULL,
                        "the hand-off screen is drawn before the restart");
        shot("swupdate-handoff");
        host_firmware.busy = false;
        host_update_fw_ready = false;
    }

    printf("addapp selftest: %s\n", fails ? "FAILED" : "ok");
    return fails;
}

static int apps_selftest(void) {
    host_preview_reset_apps_state();
    host_preview_set_apps(3);
    mos_home_refresh();
    mos_home_show(false);
    mos_settings_show(true);
    lv_obj_t* scr = lv_screen_active();
    int fails = 0;

    fails += expect(find_control(scr, &lv_label_class, "Settings") &&
                    find_control(scr, &lv_label_class, "Calculator") &&
                    find_control(scr, &lv_label_class, "Converter"),
                    "Settings lists the installed apps");
    fails += expect(!find_control(scr, &lv_label_class, "Remove app"),
                    "the app list has no remove action");
    fails += expect(click_label_pump(scr, "Calculator"), "tapping an app selects its row");
    fails += expect(find_control(scr, &lv_label_class, "App ID") &&
                    find_control(scr, &lv_label_class, "calculator") &&
                    find_control(scr, &lv_label_class, "Version") &&
                    find_control(scr, &lv_label_class, "1.0") &&
                    find_control(scr, &lv_label_class, "46 KB") &&
                    find_control(scr, &lv_label_class, "Installed") &&
                    find_control(scr, &lv_label_class, "Remove app") &&
                    find_control(scr, &lv_label_class, "Back") &&
                    find_control(scr, &lv_label_class, "Done"),
                    "details shows identity, version, size, state and Remove");
    fails += expect(host_open_calls() == 0,
                    "selecting an app shows details instead of launching it");
    shot("app-details");

    fails += expect(click_label_pump(scr, "Remove app") &&
                    find_control(scr, &lv_label_class, "Remove this app?") &&
                    find_control(scr, &lv_label_class, "Cancel") &&
                    find_control(scr, &lv_label_class, "Remove") &&
                    host_remove_calls() == 0,
                    "Remove opens an explicit confirmation without removing");
    shot("app-remove-confirm");
    fails += expect(click_label_pump(scr, "Cancel") &&
                    find_control(scr, &lv_label_class, "Remove app") &&
                    find_control(scr, &lv_label_class, "App ID") &&
                    !find_control(scr, &lv_label_class, "Remove this app?") &&
                    host_remove_calls() == 0,
                    "Cancel keeps the app and returns to details");
    fails += expect(click_label_pump(scr, "Back") &&
                    find_control(scr, &lv_label_class, "Settings") &&
                    find_control(scr, &lv_label_class, "Converter") &&
                    !find_control(scr, &lv_label_class, "App ID"),
                    "Back returns from details to the Settings list");

    fails += expect(click_label_pump(scr, "Converter"), "open Converter details");
    host_fail_next_remove();
    fails += expect(click_label_pump(scr, "Remove app") &&
                    click_label_pump(scr, "Remove") &&
                    host_remove_calls() == 1 &&
                    strcmp(host_removed_id(), "converter") == 0 &&
                    host_removed_keep_data() &&
                    find_control(scr, &lv_label_class,
                                 "Could not remove Converter completely (error -5).") &&
                    find_control(scr, &lv_label_class, "Remove app"),
                    "failed removal keeps the app and shows the error");
    shot("app-remove-failed");
    fails += expect(click_label_pump(scr, "Back") &&
                    find_control(scr, &lv_label_class, "Converter") &&
                    find_control(scr, &lv_label_class, "Dictionary"),
                    "a failed app remains visible in Settings");

    fails += expect(click_label_pump(scr, "Converter"), "reopen Converter details");
    fails += expect(click_label_pump(scr, "Remove app") &&
                    click_label_pump(scr, "Remove") &&
                    host_remove_calls() == 2 &&
                    strcmp(host_removed_id(), "converter") == 0 &&
                    host_removed_keep_data() &&
                    !find_control(scr, &lv_label_class, "Converter") &&
                    find_control(scr, &lv_label_class, "Calculator") &&
                    find_control(scr, &lv_label_class, "Dictionary") &&
                    mos_app_count() == 2 &&
                    find_control(lv_layer_top(), &lv_label_class, "Removed Converter. Data kept."),
                    "successful removal refreshes the Settings list");
    shot("app-removed");

    fails += expect(click_label_pump(scr, "Dictionary"), "open Dictionary details");
    fails += expect(click_label_pump(scr, "Remove app") &&
                    find_control(scr, &lv_label_class, "Remove this app?"),
                    "confirmation opens again");
    fails += expect(mos_settings_back() &&
                    find_control(scr, &lv_label_class, "Remove app") &&
                    !find_control(scr, &lv_label_class, "Cancel"),
                    "Back closes confirmation before leaving details");
    fails += expect(mos_settings_back() &&
                    find_control(scr, &lv_label_class, "Settings") &&
                    !find_control(scr, &lv_label_class, "Remove app"),
                    "Back from details returns to the Settings list");
    fails += expect(!mos_settings_back(), "Back from the Settings root leaves it to the shell");

    mos_settings_show(false);
    printf("manager selftest: %s\n", fails == 0 ? "ok" : "FAILED");
    return fails;
}

/* Exercises the icon loader/cache against MOS_PREVIEW_APPS_ROOT (staged by
 * test_icons.py). No LVGL widgets: this is the C side of W36. */
static int icon_selftest(void) {
    int fails = 0;
    const lv_image_dsc_t* dsc = mos_icon_for_app("calculator");
    fails += expect(dsc != NULL, "calculator icon.mosic loads");
    if (dsc) {
        fails += expect(dsc->header.cf == LV_COLOR_FORMAT_I1, "colour format is I1");
        fails += expect(dsc->header.w == 80 && dsc->header.h == 80, "80x80");
        fails += expect(dsc->header.stride == 10, "stride is (80+7)/8 = 10");
        fails += expect(dsc->data_size == 8 + 10 * 80, "palette + rows size");
        fails += expect(dsc->data && dsc->data[0] == 0 && dsc->data[1] == 0 &&
                           dsc->data[2] == 0 && dsc->data[3] == 0xFF,
                       "palette[0] is black");
        fails += expect(dsc->data && dsc->data[4] == 0xFF && dsc->data[7] == 0xFF,
                       "palette[1] is white");
    }
    fails += expect(mos_icon_for_app("no-such-app") == NULL, "missing app returns NULL");
    fails += expect(mos_icon_for_app("../etc") == NULL, "path-like id is rejected");
    fails += expect(mos_icons_cached() == 1, "one icon cached");
    fails += expect(dsc && mos_icon_for_app("calculator") == dsc, "second lookup hits the cache");
    mos_icons_reset();
    fails += expect(mos_icons_cached() == 0, "reset frees the cache");
    fails += expect(mos_icon_for_app("calculator") != NULL, "reload after reset works");
    mos_icons_reset();
    printf("icon selftest: %s\n", fails == 0 ? "ok" : "FAILED");
    return fails;
}

#include "now_playing_tests.inc"

static int reader_follow_selftest(void) {
    int fails = 0;
    const char* txt_json =
        "{\"version\":1,\"book_id\":\"b1\",\"epub\":\"books/Test.txt\","
        "\"chapters\":["
        "{\"audio\":\"a/ch1.mp3\",\"chapter\":0},"
        "{\"audio\":\"b/ch1.mp3\",\"chapter\":3},"
        "{\"audio\":\"ch3.mp3\",\"chapter\":5}"
        "]}";
    shell_follow_state_t st;
    shell_follow_parse(txt_json, strlen(txt_json), &st);
    shell_follow_associate(&st, "/sdcard/metalio/e-ink/user/books/Test.txt");
    fails += expect(st.associated, "mapped txt book associates");
    fails += expect(st.mapping_enabled, "mapped txt book enables read-along");

    /* active audio chapter -> text chapter */
    int idx = shell_follow_find_audio(&st, "/sdcard/metalio/e-ink/user/audiobooks/Book/a/ch1.mp3",
                                     "/sdcard/metalio/e-ink/user/audiobooks/Book");
    shell_follow_update(&st, idx);
    fails += expect(idx == 0, "first audio chapter found");
    fails += expect(st.text_chapter == 0, "first audio chapter maps to text ch 0");

    idx = shell_follow_find_audio(&st, "/sdcard/metalio/e-ink/user/audiobooks/Book/b/ch1.mp3",
                                 "/sdcard/metalio/e-ink/user/audiobooks/Book");
    shell_follow_update(&st, idx);
    fails += expect(idx == 1, "second audio chapter found by full relative path");
    fails += expect(st.text_chapter == 3, "second audio chapter maps to text ch 3");

    /* basename collision: a/ch1.mp3 and b/ch1.mp3 must not collide */
    idx = shell_follow_find_audio(&st, "/sdcard/metalio/e-ink/user/audiobooks/Book/a/ch1.mp3",
                                 "/sdcard/metalio/e-ink/user/audiobooks/Book");
    fails += expect(idx == 0, "basename collision avoided (a/ch1.mp3 -> 0)");

    char folder[SHELL_FOLLOW_PATH_MAX], next[SHELL_FOLLOW_PATH_MAX];
    fails += expect(shell_follow_folder("user/audiobooks/Book/a/ch1.mp3", folder) &&
                    shell_follow_folder("user/audiobooks/Book/b/ch1.mp3", next) &&
                    strcmp(folder, next) == 0, "chapter subdirectories share one map");
    fails += expect(shell_follow_folder("user/audiobooks/Other/a/ch1.mp3", next) &&
                    strcmp(folder, next) != 0 &&
                    shell_follow_find_audio(&st, "user/audiobooks/Other/a/ch1.mp3", folder) < 0,
                    "same filename in another audiobook cannot reuse current map");

    /* different open book is not associated */
    shell_follow_state_t st2;
    shell_follow_parse(txt_json, strlen(txt_json), &st2);
    shell_follow_associate(&st2, "/sdcard/metalio/e-ink/user/books/Other.txt");
    fails += expect(!st2.associated, "different open book is not associated");
    fails += expect(!st2.mapping_enabled, "different open book disables read-along");

    /* reversed mapping invalid */
    const char* rev_json =
        "{\"version\":1,\"epub\":\"books/Test.txt\","
        "\"chapters\":["
        "{\"audio\":\"c1.mp3\",\"chapter\":5},"
        "{\"audio\":\"c2.mp3\",\"chapter\":2}"
        "]}";
    shell_follow_state_t st3;
    shell_follow_parse(rev_json, strlen(rev_json), &st3);
    fails += expect(!st3.mapping_valid, "reversed mapping is invalid");

    /* out-of-range mapping invalid */
    const char* oor_json =
        "{\"version\":1,\"epub\":\"books/Test.txt\","
        "\"chapters\":["
        "{\"audio\":\"c1.mp3\",\"chapter\":1000001}"
        "]}";
    shell_follow_state_t st4;
    shell_follow_parse(oor_json, strlen(oor_json), &st4);
    fails += expect(!st4.mapping_valid, "out-of-range mapping is invalid");

    /* missing book.json -> audio-only */
    shell_follow_state_t st5;
    shell_follow_parse(NULL, 0, &st5);
    fails += expect(!st5.parse_ok, "missing book.json is audio-only");
    /* no BOOK session -> inactive: helper has no session; status reflects audio-only */
    fails += expect(strstr(st5.status, "Audio only") != NULL, "missing book.json stays audio-only");

    printf("reader-follow selftest: %s\n", fails == 0 ? "ok" : "FAILED");
    return fails;
}

int main(int argc, char** argv) {
    s_out = argc > 1 ? argv[1] : "out";
    const char* stage = argc > 2 ? argv[2] : "all";

    setenv("TZ", "UTC", 1);
    tzset();

    if (!sim_display_init(684, 1216)) {
        fprintf(stderr, "display init failed\n");
        return 1;
    }

    if (strcmp(stage, "canvas-input") == 0) return host_canvas_input_test();
    if (strcmp(stage, "reader-input") == 0) {
        int fail=host_canvas_input_test();
        return fail ? 10 : 0;
    }
    if (strcmp(stage, "reader-capture") == 0) {
        int fail = host_canvas_input_test();
        return fail ? 10 : 0;
    }
    if (strcmp(stage, "reader-follow") == 0) {
        int fail = reader_follow_selftest();
        return fail ? 10 : 0;
    }

    /* Before the home builds its tiles: the cache must start empty. */
    if (strcmp(stage, "icons") == 0) {
        const int fails = icon_selftest();
        lv_obj_clean(lv_layer_top());
        return fails == 0 ? 0 : 10;
    }

    /* The other two home layouts: one process each, so the variant setting is
     * read at build time exactly as on the device. */
    if (strcmp(stage, "recent") == 0) host_preview_set_home_variant(2);
    if (strcmp(stage, "reading") == 0) host_preview_set_home_variant(1);

    lv_obj_t* scr = lv_screen_active();
    mos_ui_build_chrome(scr);
    mos_home_build(scr);
    mos_settings_build(scr);
    mos_shell_overlay_init();
    mos_shell_shade_init();

    if (strcmp(stage,"camera")==0) return camera_selftest() ? 10:0;
    if (strcmp(stage, "branding") == 0) return branding_selftest() ? 10 : 0;
    if (strcmp(stage, "addapp") == 0) return addapp_selftest() ? 10 : 0;
    if (strcmp(stage, "nowplaying") == 0) return nowplaying_selftest() ? 10 : 0;

    if (strcmp(stage, "wifi") == 0) return wifi_selftest() ? 10 : 0;
    if (strcmp(stage, "bluetooth") == 0) return bluetooth_selftest() ? 10 : 0;
    if (strcmp(stage, "manager") == 0) return apps_selftest() ? 10 : 0;
    if (strcmp(stage, "firmware") == 0) return firmware_selftest() ? 10 : 0;
    if (strcmp(stage, "fwroles") == 0) {
        wifi_time = lv_tick_get();
        lv_tick_set_cb(wifi_tick);
        const fwroles_ops_t ops = {find_control, click_label_pump, wifi_advance, expect};
        return host_fwroles_test(&ops, s_out) ? 10 : 0;
    }
    if (strcmp(stage, "side") == 0) return side_selftest() ? 10 : 0;
    if (strcmp(stage, "power") == 0) return power_selftest() ? 10 : 0;
    if (strcmp(stage, "power-battery") == 0) return power_battery_selftest() ? 10 : 0;
    if (strcmp(stage, "power-light") == 0) return power_light_selftest() ? 10 : 0;
    if (strcmp(stage, "power-hold") == 0) return power_hold_selftest() ? 10 : 0;
    if (strcmp(stage, "web") == 0) {
        mos_home_show(false);
        mos_settings_show(false);
        int fails = 0;
        fails += expect(mos_shell_web_open(), "web opens");
        lv_obj_t* scr = lv_screen_active();
        fails += expect(find_control(scr, &lv_textarea_class, NULL) != NULL, "address field present");
        fails += expect(find_control(scr, &lv_keyboard_class, NULL) != NULL, "on-screen keyboard present");
        shot("web-address");
        /* loading frame: start a fetch (worker runs synchronously in preview) */
        lv_textarea_set_text(find_control(scr, &lv_textarea_class, NULL), "https://example.com");
        mos_shell_web_load_url(NULL);
        shot("web-loading");
        mos_shell_web_poll();
        mos_shell_web_poll();
        fails += expect(find_control(scr, &lv_label_class, "Page 1/1") != NULL ||
                        find_control(scr, &lv_label_class, "link") != NULL,
                       "article rendered");
        fails += expect(find_control(scr, &lv_label_class, "Back") != NULL &&
                        find_control(scr, &lv_label_class, "Reload") != NULL,
                       "back/forward/reload present");
        shot("web-article");
        mos_shell_web_load_url("https://example.com/site");
        fails += expect(find_control(scr, &lv_label_class, "Reader") != NULL, "site view is the default, with a Reader toggle");
        fails += expect(find_control(scr, &lv_label_class, "Example News") != NULL &&
                        find_control(scr, &lv_label_class, "Hello - site view") != NULL,
                        "site view draws page text, entities decoded");
        fails += expect(!find_control(scr, &lv_label_class, "AD TEXT") &&
                        !find_control(scr, &lv_label_class, "HIDDEN TEXT") &&
                        !find_control(scr, &lv_label_class, "SCRIPT TEXT"),
                        "site view hides display:none, hidden and script content");
        {
            lv_obj_t* story = find_control(scr, &lv_label_class, "story");
            fails += expect(story && lv_obj_has_flag(story, LV_OBJ_FLAG_CLICKABLE) &&
                            lv_obj_get_style_text_decor(story, 0) == LV_TEXT_DECOR_UNDERLINE,
                            "site links are tappable and underlined despite CSS");
        }
        shot("web-site");
        fails += expect(click_label(scr, "Reader") && find_control(scr, &lv_label_class, "Site") != NULL,
                        "toggle to Reader view");
        shot("web-site-reader");
        fails += expect(click_label(scr, "Site") && find_control(scr, &lv_label_class, "Reader") != NULL,
                        "toggle back to Site view");
        mos_shell_web_show_links();
        fails += expect(find_control(scr, &lv_label_class, "Links") != NULL, "links menu present");
        shot("web-links");
        /* error case */
        mos_shell_web_load_url("https://error.example");
        mos_shell_web_poll();
        shot("web-error");
        lv_obj_t* root = mos_shell_app_root();
        mos_shell_web_load_url("https://example.com/long");
        size_t total = 0;
        bool intact = true;
        int pages = 0;
        do {
            lv_obj_t* body = lv_obj_get_child(root, 1);
            for (uint32_t j = 0; j < lv_obj_get_child_count(body); ++j) {
                lv_obj_t* label = lv_obj_get_child(body, j);
                if (!lv_obj_check_type(label, &lv_label_class)) { intact = false; break; }
                const char* str = lv_label_get_text(label);
                if (!lv_obj_has_flag(label, LV_OBJ_FLAG_CLICKABLE) ||
                    ((unsigned char)*str & 0xc0) == 0x80) intact = false;
                while (*str) {
                    if (*str++ != "abc\xc3\xa9"[total % 5]) intact = false;
                    ++total;
                }
            }
            ++pages;
        } while (pages < 100 && click_label(root, "Next"));
        fails += expect(intact && total == 2000 && pages > 1, "all long UTF-8 link bytes across pages");
        mos_shell_web_load_url("https://example.com/b");
        fails += expect(click_label(root, "Back") && find_control(root, &lv_label_class, "Prev") &&
                        !find_control(root, &lv_label_class, "Next"), "Back restores final article page");
        fails += expect(click_label(root, "Reload") && click_label(root, "Fwd") &&
                        find_control(root, &lv_label_class, "https://example.com/b"),
                        "Reload preserves Forward");
        extern bool host_defer_web;
        extern void host_web_finish(void);
        host_defer_web = true;
        mos_shell_web_load_url("https://example.com/slow");
        mos_shell_web_close();
        lv_obj_clean(root);
        mos_label(root, "Notes marker", mos_font_body());
        host_web_finish();
        mos_shell_web_poll();
        fails += expect(!mos_shell_web_visible() && find_control(root, &lv_label_class, "Notes marker"),
                        "late completion cannot replace next app");
        lv_obj_clean(root);
        fails += expect(mos_shell_web_open() && find_control(root, &lv_textarea_class, NULL),
                        "reopened Web has fresh address field");
        mos_shell_web_load_url("https://example.com/slow");
        mos_shell_web_close();
        lv_obj_clean(root);
        mos_shell_web_open();
        mos_shell_web_load_url("https://example.com/fresh");
        host_web_finish();
        mos_shell_web_poll();
        host_web_finish();
        mos_shell_web_poll();
        fails += expect(find_control(root, &lv_label_class, "https://example.com/fresh") != NULL,
                        "reopen serializes fresh request behind cancelled worker");
        host_defer_web = false;
        mos_shell_web_close();
        return fails == 0 ? 0 : 10;
    }
    if (strcmp(stage, "transfer") == 0) {
        int fails = 0;
        char st[32];
        extern mos_hal_refresh_t host_last_refresh;
        mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
        fails += expect(click_label_pump(lv_layer_top(), "Clean screen") &&
                        !mos_shell_shade_visible() && host_last_refresh == MOS_HAL_REFRESH_CLEAN,
                        "Clean screen closes controls and requests erase then redraw");
        mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
        fails += expect(click_label_pump(lv_layer_top(), "Transfer") && mos_transfer_visible(),
                        "shade Transfer opens the chooser while sharing is off");
        fails += expect(!mos_fileshare_running(), "opening Transfer does not start network sharing");
        mos_transfer_status(st, sizeof(st));
        fails += expect(strcmp(st, "Off") == 0, "transfer starts off");
        fails += expect(mos_fileshare_start() == MOS_FILESHARE_OK, "network sharing starts");
        /* Rebuild with the running state so the screenshot shows the address. */
        mos_transfer_close();
        mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
        fails += expect(click_label_pump(lv_layer_top(), "Transfer") && mos_transfer_visible() && mos_fileshare_running(),
                        "shade Transfer opens the chooser without stopping active sharing");
        mos_transfer_status(st, sizeof(st));
        fails += expect(strcmp(st, "Network") == 0, "tile reads Network");
        shot("transfer");
        fails += expect(mos_transfer_close() && !mos_transfer_visible(), "transfer page closes");
        return fails == 0 ? 0 : 10;
    }
    if (strcmp(stage, "gesture") == 0) {
        const int fails = gesture_selftest() + refresh_selftest();
        lv_obj_clean(lv_layer_top());
        return fails == 0 ? 0 : 10;
    }

    if (strcmp(stage, "cellular") == 0) {
        static const struct { const char* state; const char* label; } cases[] = {
            {"absent", "Wi-Fi only"}, {"no-sim", "No SIM"},
            {"detecting", "Detecting"}, {"registering", "Registering"},
            {"timeout", "No service"}, {"denied", "Reg. denied"},
            {"off", "Off"}, {"signal", "-69 dBm"}, {"online", "Vodafone"}
        };
        int fails = 0;
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            setenv("MOS_PREVIEW_CELL_STATE", cases[i].state, 1);
            mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
            fails += expect(find_control(lv_layer_top(), &lv_label_class, cases[i].label) != NULL,
                            cases[i].label);
            char name[64];
            snprintf(name, sizeof(name), "cellular-%s", cases[i].state);
            shot(name);
            mos_shell_shade_hide_now();
        }
        unsetenv("MOS_PREVIEW_CELL_STATE");
        return fails == 0 ? 0 : 10;
    }

    if (strcmp(stage, "recent") == 0) {
        host_preview_set_apps(12);
        mos_home_refresh();
        shot("home-C-recent-row");
        lv_obj_clean(lv_layer_top());
        return 0;
    }

    if (strcmp(stage, "reading") == 0) {
        host_preview_set_apps(12);
        mos_home_refresh();
        shot("home-B-reading-card");
        lv_obj_clean(lv_layer_top());
        return 0;
    }

    if (strcmp(stage, "empty") != 0) {
        /* (a) first run: the intentional empty home. */
        host_preview_set_apps(0);
        mos_home_refresh();
        shot("home-A-empty-state");

        /* (b) twelve apps, page 1. */
        host_preview_set_apps(12);
        mos_home_refresh();
        shot("home-A-grid");

        /* (c) notifications shade with the reading card and one note. */
        mos_shade_notify_now("Screenshot saved", "Saved to /metalio/e-ink/screenshots", "system");
        mos_shell_shade_show_now(MOS_SHELL_SHADE_NOTIFICATIONS);
        shot("shade-notifications");
        mos_shell_shade_hide_now();

        /* (e) control centre with stub services present. */
        mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
        shot("shade-controls");
        mos_shell_shade_hide_now();
    }

    if (strcmp(stage, "all") != 0) {
        /* (d) no notifications and no book open: both empty states. */
        host_preview_set_reader(false);
        mos_shell_shade_show_now(MOS_SHELL_SHADE_NOTIFICATIONS);
        shot("shade-notifications-empty");
        mos_shell_shade_hide_now();
    }

    lv_obj_clean(lv_layer_top());
    return 0;
}
