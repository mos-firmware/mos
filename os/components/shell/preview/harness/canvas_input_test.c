/* Real device ABI + LVGL pointer routing; do not send synthetic widget events. */
#include <stdio.h>
#include "shell_internal.h"

static lv_point_t point;
static bool pressed;
static int down, move, up, keys, failures;
static mos_touch_event_t released;

static void check(bool ok, const char* label) {
    printf("%s  %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) ++failures;
}

static void read_pointer(lv_indev_t* dev, lv_indev_data_t* data) {
    (void)dev;
    data->point = point;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void event(void* widget, mos_event_t type, void* data, void* ctx) {
    (void)widget; (void)ctx;
    if (type == MOS_EVENT_KEY) { ++keys; return; }
    if (type != MOS_EVENT_TOUCH) return;
    mos_touch_event_t* touch = data;
    if (touch->phase == MOS_TOUCH_DOWN) ++down;
    if (touch->phase == MOS_TOUCH_MOVE) ++move;
    if (touch->phase == MOS_TOUCH_UP) { ++up; released = *touch; }
}

int host_canvas_input_test(void) {
    mos_shell_abi_init();
    const struct mos_api* api = mos_shell_abi_group();
    lv_obj_t* root = api->root(NULL);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(root);
    lv_obj_t* canvas = api->canvas(NULL, root, (mos_rect_t){20, 30, 600, 1000}, event, NULL);
    check(canvas && lv_obj_has_flag(canvas, LV_OBJ_FLAG_CLICKABLE), "device canvas accepts pointer hit testing");
    check(canvas && !lv_obj_has_flag(canvas, LV_OBJ_FLAG_SCROLLABLE), "device canvas leaves gestures to the app");
    api->focus(NULL, canvas);
    check(lv_group_get_focused(mos_input_app_group()) == canvas, "canvas joins the app key group");
    lv_group_send_data(mos_input_app_group(), LV_KEY_RIGHT);
    check(keys == 1, "focused canvas receives navigation keys");
    lv_obj_update_layout(lv_screen_active());
    lv_indev_t* pointer = lv_indev_create();
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(pointer, read_pointer);
    point = (lv_point_t){120, 274}; /* root starts below 44 px status bar */
    pressed = true; lv_indev_read(pointer);
    point = (lv_point_t){123, 276}; lv_indev_read(pointer);
    pressed = false; lv_indev_read(pointer);
    check(down == 1 && move >= 1 && up == 1, "real pointer delivers DOWN MOVE UP to device canvas");
    check(released.x == 103 && released.y == 202 && released.start_x == 100 && released.start_y == 200,
          "touch coordinates are local to the canvas, including start position");
    lv_indev_delete(pointer);
    api->destroy(NULL, canvas);
    return failures ? 10 : 0;
}
