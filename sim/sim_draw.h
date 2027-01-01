/*
 * 1-bit drawing primitives shared by the simulator: the ABI canvas, the mock
 * home icons and the status bar all draw into an I1 buffer with these.
 *
 * Bit layout matches the panel pipeline and mos_bitmap_t: MSB first, 1 = white,
 * 0 = black. A "level" is 0 (black) .. 255 (white); values >= 128 set the bit.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <lvgl.h>

#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *bits;
    int32_t w;
    int32_t h;
    int32_t stride;
} sim_bits;

int32_t sim_bits_stride(int32_t width);
void sim_bits_init(sim_bits *b, uint8_t *data, int32_t w, int32_t h, int32_t stride);

void sim_bits_clear(sim_bits *b, uint8_t level);
void sim_bits_pixel(sim_bits *b, int32_t x, int32_t y, uint8_t level);
uint8_t sim_bits_get(const sim_bits *b, int32_t x, int32_t y);

void sim_bits_hline(sim_bits *b, int32_t x, int32_t y, int32_t len, uint8_t level);
void sim_bits_vline(sim_bits *b, int32_t x, int32_t y, int32_t len, uint8_t level);
void sim_bits_line(sim_bits *b, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t thickness, uint8_t level);
void sim_bits_rect(sim_bits *b, mos_rect_t r, uint8_t level, int32_t thickness, bool fill);
void sim_bits_round_rect(sim_bits *b, mos_rect_t r, int32_t radius, uint8_t level, int32_t thickness, bool fill);
void sim_bits_circle(sim_bits *b, int32_t cx, int32_t cy, int32_t radius, uint8_t level, int32_t thickness,
                     bool fill);

/* Text with a real LVGL font (montserrat on the host): same glyph placement
 * and advance as LVGL's own label renderer, thresholded to 1 bit. */
void sim_bits_text(sim_bits *b, const lv_font_t *font, int32_t x, int32_t y, const char *text, uint8_t level);
int32_t sim_text_width(const lv_font_t *font, const char *text);
int32_t sim_text_height(const lv_font_t *font);

/* mos_bitmap_t -> 1-bit buffer, thresholded. Supports I1 and L8. */
void sim_bits_blit(sim_bits *b, const mos_bitmap_t *bitmap, int32_t x, int32_t y, uint8_t threshold);

/* Presentation helper: LVGL's I1 image blending is not usable on this branch,
 * so 1-bit art is shown as an A8 ink mask (255 = black ink, 0 = transparent)
 * recoloured to black. Memory is host-only and cheap. */
void sim_bits_to_a8(const sim_bits *b, uint8_t *a8);
lv_image_dsc_t *sim_image_dsc_create_a8(uint8_t *a8, int32_t w, int32_t h);

#ifdef __cplusplus
}
#endif
