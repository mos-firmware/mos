/*
 * LVGL 9.5 configuration for the Mos desktop simulator.
 *
 * Mirrors the device's lv_conf essentials: 1-bit colour (I1), no OS abstraction
 * (the sim drives lv_timer_handler itself), CLIB malloc/string, DPI 130.
 * Everything not set here falls back to lv_conf_internal.h defaults.
 */
#ifndef LV_CONF_H
#define LV_CONF_H

/* 1 bit per pixel, exactly what the EPD pipeline uses. */
#define LV_COLOR_DEPTH 1

#define LV_USE_STDLIB_MALLOC LV_STDLIB_CLIB
#define LV_USE_STDLIB_STRING LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB

#define LV_DEF_REFR_PERIOD 33
#define LV_DPI_DEF 130

#define LV_DRAW_BUF_STRIDE_ALIGN 1
#define LV_DRAW_BUF_ALIGN 4

/* I1 source images and I1 blending (the device enables this too). */
#define LV_DRAW_SW_SUPPORT_I1 1

#define LV_USE_LOG 1
#define LV_LOG_LEVEL LV_LOG_LEVEL_WARN
#define LV_LOG_PRINTF 1

#define LV_USE_FONT_PLACEHOLDER 1

/* No decoded-image cache: canvas/app pixel buffers are mutated in place. */
#define LV_CACHE_DEF_SIZE 0

/* The sizes the ABI's font_load(size) maps onto. */
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_18 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_22 1
#define LV_FONT_MONTSERRAT_24 1
#define LV_FONT_MONTSERRAT_26 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_FONT_MONTSERRAT_30 1
#define LV_FONT_MONTSERRAT_32 1
#define LV_FONT_MONTSERRAT_34 1
#define LV_FONT_MONTSERRAT_36 1
#define LV_FONT_MONTSERRAT_40 1
#define LV_FONT_MONTSERRAT_44 1
#define LV_FONT_MONTSERRAT_48 1
#define LV_FONT_DEFAULT &lv_font_montserrat_20

#endif /* LV_CONF_H */
