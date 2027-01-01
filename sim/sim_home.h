/* Mock home screen and status bar for the simulator (no firmware needed). */
#pragma once

#include <stdint.h>

#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 684x44 monochrome status bar: time left, Wi-Fi + battery right. */
lv_obj_t *sim_status_bar_create(lv_obj_t *parent, int32_t width);

/* Builds the iPhone-style home screen (design/iphone/NOTES.md) on the active
 * screen, status bar included. Uses the full 684x1216 area. */
void sim_home_create(int32_t width, int32_t height);

#ifdef __cplusplus
}
#endif
