/* Simulator display: I1 full-screen buffer, PNG snapshots. */
#include "sim_display.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sim_png.h"

static lv_display_t *g_display;
static uint8_t *g_fb;
static int32_t g_width;
static int32_t g_height;
static int32_t g_stride;

static uint32_t tick_cb(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void delay_cb(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *px_map) {
    (void)area;
    (void)px_map; /* render mode FULL: the pixels are already in g_fb */
    lv_display_flush_ready(display);
}

/* LVGL 9.5 stores an indexed image's palette *before* its pixels and its
 * goto_xy() skips those bytes, so the framebuffer needs that prefix. */

bool sim_display_init(int32_t width, int32_t height) {
    if (width <= 0 || height <= 0) {
        return false;
    }
    lv_init();
    lv_tick_set_cb(tick_cb);
    lv_delay_set_cb(delay_cb);

    g_width = width;
    g_height = height;
    g_stride = (width + 7) / 8;

    /* LV_DRAW_BUF_STRIDE_ALIGN is 1 in lv_conf.h, so the draw buffer stride is
     * exactly ceil(w/8) and matches the PNG writer. */
    size_t pixels = (size_t)g_stride * (size_t)height;
    size_t bytes = pixels + SIM_PALETTE_BYTES + 16;
    g_fb = (uint8_t *)malloc(bytes);
    if (g_fb == NULL) {
        return false;
    }
    memset(g_fb, 0xFF, bytes);

    g_display = lv_display_create(width, height);
    lv_display_set_color_format(g_display, LV_COLOR_FORMAT_I1);
    lv_display_set_flush_cb(g_display, flush_cb);
    lv_display_set_buffers(g_display, g_fb, NULL, (uint32_t)bytes, LV_DISPLAY_RENDER_MODE_FULL);

    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_remove_style_all(screen);
    lv_obj_set_style_bg_color(screen, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_screen_load(screen);
    return true;}

lv_display_t *sim_display(void) {
    return g_display;
}

int32_t sim_display_width(void) {
    return g_width;
}

int32_t sim_display_height(void) {
    return g_height;
}

int32_t sim_display_stride(void) {
    return g_stride;
}

const uint8_t *sim_display_buffer(void) {
    return g_fb;
}

void sim_display_pump(void) {
    for (int i = 0; i < 4; ++i) {
        lv_timer_handler();
    }
    lv_refr_now(g_display);
}

bool sim_display_snapshot(const char *path) {
    if (path == NULL || g_fb == NULL) {
        return false;
    }
    lv_refr_now(g_display);

    uint8_t *pixels = g_fb + SIM_PALETTE_BYTES;
    /* White padding bits outside the last byte of each row. */
    int32_t used = g_width & 7;
    if (used != 0) {
        uint8_t mask = (uint8_t)(0xFFu >> used);
        for (int32_t y = 0; y < g_height; ++y) {
            pixels[(size_t)y * (size_t)g_stride + (size_t)g_stride - 1] |= mask;
        }
    }
    return sim_png_write_i1(path, pixels, g_width, g_height, g_stride);
}
