/*
 * Simulator display: one LVGL display in I1 (1 bit per pixel), full-screen
 * buffer, flush straight into PNG. Matches the device pipeline: 684x1216,
 * ILP32 I1, no grey levels.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/* LVGL 9.5 stores an indexed image's palette *before* its pixels and its
 * goto_xy() skips those bytes, so the framebuffer carries that prefix. */
#define SIM_PALETTE_BYTES (LV_COLOR_INDEXED_PALETTE_SIZE(LV_COLOR_FORMAT_I1) * 4)

bool sim_display_init(int32_t width, int32_t height);
lv_display_t *sim_display(void);
int32_t sim_display_width(void);
int32_t sim_display_height(void);
int32_t sim_display_stride(void);
const uint8_t *sim_display_buffer(void);

/* Runs pending timers and forces a refresh. */
void sim_display_pump(void);

/* Renders and writes the framebuffer to a 1-bit PNG. */
bool sim_display_snapshot(const char *path);

#ifdef __cplusplus
}
#endif
