/* UI task only. Screen sleep keeps the app, audio and radios running, so it
 * still drains the battery: shell_power.c turns the device off afterwards. */
#include <stdio.h>
#include "esp_log.h"
#include "mos_audio.h"
#include "shell_internal.h"

#define TRACK_HEIGHT 304
static lv_obj_t *sleep_page, *meter, *fill, *number, *speaker;
static lv_timer_t* hide_timer;
static bool grabbed, moved;
static int meter_level, anchor_level, anchor_y, saved_level;

static void hide_meter(lv_timer_t* timer) {
    if (hide_timer && !timer) lv_timer_delete(hide_timer);
    hide_timer = NULL;
    if (meter) lv_obj_delete(meter);
    meter = fill = number = speaker = NULL;
}

static void volume_meter(int value) {
    const int height = TRACK_HEIGHT;
    meter_level = value;
    if (!meter) {
        meter = mos_obj(lv_layer_sys());
        lv_obj_set_size(meter, 84, height + 116);
        mos_card_style(meter, 42, 3);
        lv_obj_align(meter, LV_ALIGN_RIGHT_MID, -16, -36);
        number = mos_label(meter, "", mos_font_caption());
        lv_obj_align(number, LV_ALIGN_TOP_MID, 0, 18);
        speaker = mos_label(meter, "", mos_font_body());
        lv_obj_align(speaker, LV_ALIGN_BOTTOM_MID, 0, -14);
        lv_obj_t* track = mos_obj(meter);
        lv_obj_set_size(track, 40, height + 4);
        mos_card_style(track, 20, 2);
        lv_obj_center(track);
        lv_obj_set_style_clip_corner(track, true, 0);
        fill = mos_obj(track);
        lv_obj_set_width(fill, 36);
        lv_obj_set_style_bg_color(fill, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
        lv_obj_align(fill, LV_ALIGN_BOTTOM_MID, 0, 0);
    }
    char text[12];
    snprintf(text, sizeof(text), "%d", value);
    lv_label_set_text(number, text);
    lv_label_set_text(speaker, !value ? LV_SYMBOL_MUTE :
                      value < 50 ? LV_SYMBOL_VOLUME_MID : LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_height(fill, height * value / 100);
    if (hide_timer) lv_timer_reset(hide_timer);
    else {
        hide_timer = lv_timer_create(hide_meter, 2600, NULL);
        if (hide_timer) lv_timer_set_repeat_count(hide_timer, 1);
    }
}

static void finish_drag(void) {
    if (!grabbed) return;
    grabbed = false;
    if (meter_level != saved_level) {
        if (mos_audio_volume(meter_level) != MOS_AUDIO_OK) mos_ui_toast("Volume unavailable");
        ESP_LOGI("mos.side", "drag volume=%d", meter_level);
        if (mos_shell_shade_kind() == MOS_SHELL_SHADE_CONTROLS)
            mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    }
    if (hide_timer) {
        lv_timer_reset(hide_timer);
        lv_timer_resume(hide_timer);
    }
}

/* Capture only gestures beginning on the visible pill. Relative motion
 * avoids a jump when the finger lands far from the current fill edge. */
bool mos_volume_touch(const mos_hal_touch_t* ev) {
    if (!meter) return false;
    if (ev->phase == MOS_HAL_TOUCH_DOWN) {
        lv_area_t area;
        lv_obj_update_layout(meter);
        lv_obj_get_coords(meter, &area);
        if (ev->x < area.x1 || ev->x > area.x2 || ev->y < area.y1 || ev->y > area.y2)
            return false;
        grabbed = true;
        moved = false;
        anchor_y = ev->y;
        saved_level = anchor_level = meter_level;
        if (hide_timer) lv_timer_pause(hide_timer);
        return true;
    }
    if (!grabbed) return false;
    int dy = anchor_y - ev->y;
    if (moved || dy >= 6 || dy <= -6) {
        moved = true;
        int level = anchor_level + (dy * 100 + (dy < 0 ? -1 : 1) * (TRACK_HEIGHT / 2)) / TRACK_HEIGHT;
        if (level < 0 || level > 100) {
            level = level < 0 ? 0 : 100;
            anchor_level = level;
            anchor_y = ev->y;
        }
        if (level != meter_level && mos_audio_volume_preview(level) == MOS_AUDIO_OK)
            volume_meter(level);
    }
    if (ev->phase == MOS_HAL_TOUCH_UP) finish_drag();
    return true;
}

bool mos_screen_asleep(void) { return sleep_page != NULL; }

static void disc(int x, int y, int diameter, lv_color_t color) {
    lv_obj_t* dot = mos_obj(sleep_page);
    lv_obj_set_size(dot, diameter, diameter);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, color, 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_align(dot, LV_ALIGN_CENTER, x, y);
}

static void show_page(const char* title, const char* hint) {
    if (sleep_page) lv_obj_delete(sleep_page);
    sleep_page = mos_obj(lv_layer_sys());
    lv_obj_set_size(sleep_page, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(sleep_page, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(sleep_page, LV_OPA_COVER, 0);
    lv_obj_add_flag(sleep_page, LV_OBJ_FLAG_CLICKABLE);
    disc(0, -94, 168, lv_color_black());
    disc(31, -121, 150, lv_color_white());
    disc(39, -116, 14, lv_color_black());
    disc(83, -168, 8, lv_color_black());
    disc(12, -200, 6, lv_color_black());
    lv_obj_align(mos_label(sleep_page, title, mos_font_title()), LV_ALIGN_CENTER, 0, 46);
    lv_obj_align(mos_label(sleep_page, hint, mos_font_caption()),
                 LV_ALIGN_CENTER, 0, 106);
    lv_obj_align(mos_label(sleep_page, "mOS", mos_font_body()), LV_ALIGN_BOTTOM_MID, 0, -64);
}

static void quiet_screen(void) {
    finish_drag();
    hide_meter(NULL);
    mos_shell_shade_hide_now();
    mos_input_cancel_gesture();
    mos_shade_sleep_light(true);
}

void mos_screen_sleep(void) {
    if (sleep_page) return;
    quiet_screen();
    show_page("Sleeping", "Press the top side button to wake");
    mos_display_request_refresh(MOS_HAL_REFRESH_FULL);
    ESP_LOGI("mos.side", "screen asleep");
}

void mos_screen_show_off(bool battery_empty) {
    if (!sleep_page) quiet_screen();
    if (battery_empty) show_page("Battery empty", "Charge it, then press the lower side button");
    else show_page("Powered off", "Press the lower side button to turn on");
    mos_display_sleep_redraw();
}

void mos_screen_wake(void) {
    if (!sleep_page || mos_shell_powering_off()) return;
    lv_obj_delete(sleep_page);
    sleep_page = NULL;
    mos_shade_sleep_light(false);
    mos_ui_refresh_chrome();
    mos_display_request_refresh(MOS_HAL_REFRESH_FULL);
    ESP_LOGI("mos.side", "screen awake");
}

#define TOP_HOLD_MS 1000u
#define LIGHT_PRESS_MAX_MS 1000u /* longer: a power-off hold that was let go */

bool mos_side_gesture(const mos_hal_key_t* key, uint32_t now_ms, mos_hal_key_id_t* out) {
    static bool top_down, light_down;
    static uint32_t top_since, light_since;
    if (!key) {
        if (!top_down || now_ms - top_since < TOP_HOLD_MS) return false;
        top_down = false; /* the release that follows does nothing */
        *out = MOS_HAL_KEY_POWER;
        return true;
    }
    *out = key->id;
    if (key->id == MOS_HAL_KEY_TOP) {
        const bool pressed = !key->pressed && top_down;
        top_down = key->pressed;
        top_since = now_ms;
        return pressed;
    }
    if (key->id == MOS_HAL_KEY_LIGHT) {
        const bool pressed = !key->pressed && light_down && now_ms - light_since < LIGHT_PRESS_MAX_MS;
        light_down = key->pressed;
        light_since = now_ms;
        return pressed;
    }
    return key->pressed;
}

bool mos_side_key(mos_hal_key_id_t key) {
    if (mos_shell_powering_off()) return true;
    if (key == MOS_HAL_KEY_LIGHT) {
        /* In the dark nothing on the screen can be read: one press must do. */
        const bool was_asleep = sleep_page != NULL;
        if (was_asleep) mos_screen_wake();
        mos_shade_light_button(was_asleep);
        return true;
    }
    if (key == MOS_HAL_KEY_TOP) {
        if (!sleep_page) return false; /* the caller goes Home */
        mos_screen_wake();
        return true;
    }
    if (key == MOS_HAL_KEY_POWER) {
        if (sleep_page) mos_screen_wake();
        else if (!mos_shell_overlay_captures_input()) mos_screen_sleep();
        return true;
    }
    if (sleep_page) return true;
    if (key != MOS_HAL_KEY_VOLUME_UP && key != MOS_HAL_KEY_VOLUME_DOWN) return false;
    if (grabbed) return true;
    int volume = mos_volume_step(key == MOS_HAL_KEY_VOLUME_UP ? 10 : -10);
    if (volume < 0) mos_ui_toast("Volume unavailable");
    else {
        volume_meter(volume);
        ESP_LOGI("mos.side", "volume=%d", volume);
    }
    return true;
}
