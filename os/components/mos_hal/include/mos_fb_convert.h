/* Pure framebuffer layout conversion, kept free of ESP-IDF so it can be unit
 * tested on the host (see host_test/test_fb_convert.c).
 *
 * UI frame:      684x1216 portrait, 1 bpp, MSB first, 1 = white, 0 = black.
 * Native frame:  1216x684 landscape, 4 bpp, two pixels/byte, 0x0 black, 0xF
 *                white, same nibble convention as epdiy's epd_draw_pixel().
 *
 * Mapping (the vendor UI's logical->physical transform):
 *     native_x = ui_y
 *     native_y = (ui_w - 1) - ui_x
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Rewrites the whole destination buffer (608 * 684 bytes for the 470 panel). */
void mos_fb_convert_i1(uint8_t* dst, int32_t native_w, int32_t native_h, const uint8_t* src, int32_t ui_w,
                       int32_t ui_h, int32_t ui_stride);

/* Converts only UI rows y0..y1 (inclusive, clamped), i.e. native columns
 * y0..y1; the rest of dst is left as it was. */
void mos_fb_convert_i1_rows(uint8_t* dst, int32_t native_w, int32_t native_h, const uint8_t* src, int32_t ui_w,
                            int32_t ui_h, int32_t ui_stride, int32_t y0, int32_t y1);

#ifdef __cplusplus
}
#endif
