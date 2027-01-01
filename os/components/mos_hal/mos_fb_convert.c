#include "mos_fb_convert.h"

#include <stdbool.h>
#include <string.h>

/* The rotation turns UI columns into native rows. Walking one UI column per
 * native row (the obvious loop) reads the PSRAM source with an 88-byte stride,
 * so almost every pixel is a cache miss. Instead take a band of UI rows at a
 * time: the band's source bytes stay in cache, and each native row receives a
 * contiguous run of BAND/2 bytes, so both sides touch memory in short runs. */
#define BAND 64 /* UI rows per band; even, so every band starts on a whole byte */

static bool args_ok(const uint8_t* dst, int32_t native_w, int32_t native_h, const uint8_t* src, int32_t ui_w,
                    int32_t ui_h, int32_t ui_stride) {
    return dst != NULL && src != NULL && native_w > 0 && native_h > 0 && ui_w > 0 && ui_h > 0 && ui_stride > 0;
}

/* Native columns [y0, y1) from UI rows [y0, y1); y0 even, y1 <= even width. */
static void convert_band_range(uint8_t* dst, size_t dst_stride, int32_t rows, const uint8_t* src, int32_t ui_w,
                               int32_t ui_stride, int32_t y0, int32_t y1) {
    for (int32_t b0 = y0; b0 < y1; b0 += BAND) {
        const int32_t b1 = (b0 + BAND < y1) ? b0 + BAND : y1;
        for (int32_t py = 0; py < rows; ++py) {
            const int32_t x_l = (ui_w - 1) - py; /* UI column feeding this native row */
            const uint8_t* col = src + (size_t)(x_l >> 3);
            const uint8_t mask = (uint8_t)(0x80u >> (x_l & 7));
            uint8_t* out = dst + (size_t)py * dst_stride + (size_t)(b0 >> 1);
            for (int32_t px = b0; px < b1; px += 2) {
                /* epd_draw_pixel(): even x -> low nibble, odd x -> high nibble. */
                const uint8_t lo = (col[(size_t)px * (size_t)ui_stride] & mask) ? 0x0F : 0x00;
                const uint8_t hi = (col[(size_t)(px + 1) * (size_t)ui_stride] & mask) ? 0xF0 : 0x00;
                *out++ = (uint8_t)(lo | hi);
            }
        }
    }
}

/* Odd native width: the last column is a lone low nibble (high stays 0). */
static void convert_last_odd(uint8_t* dst, size_t dst_stride, int32_t rows, const uint8_t* src, int32_t ui_w,
                             int32_t ui_stride, int32_t px) {
    for (int32_t py = 0; py < rows; ++py) {
        const int32_t x_l = (ui_w - 1) - py;
        uint8_t* p = dst + (size_t)py * dst_stride + (size_t)(px >> 1);
        const bool white = src[(size_t)px * (size_t)ui_stride + (size_t)(x_l >> 3)] & (uint8_t)(0x80u >> (x_l & 7));
        *p = (uint8_t)((*p & 0xF0) | (white ? 0x0F : 0x00));
    }
}

void mos_fb_convert_i1(uint8_t* dst, int32_t native_w, int32_t native_h, const uint8_t* src, int32_t ui_w,
                       int32_t ui_h, int32_t ui_stride) {
    if (!args_ok(dst, native_w, native_h, src, ui_w, ui_h, ui_stride)) {
        return;
    }
    const size_t dst_stride = (size_t)(native_w / 2);
    const int32_t rows = native_h < ui_w ? native_h : ui_w;  /* native rows fed by a UI column */
    const int32_t cols = native_w < ui_h ? native_w : ui_h;  /* native columns fed by a UI row */
    if (rows != native_h || cols != native_w || (cols & 1)) {
        /* Native pixels outside the UI stay black, as before. */
        memset(dst, 0x00, dst_stride * (size_t)native_h);
    }
    convert_band_range(dst, dst_stride, rows, src, ui_w, ui_stride, 0, cols & ~1);
    if (cols & 1) {
        convert_last_odd(dst, dst_stride, rows, src, ui_w, ui_stride, cols - 1);
    }
}

void mos_fb_convert_i1_rows(uint8_t* dst, int32_t native_w, int32_t native_h, const uint8_t* src, int32_t ui_w,
                            int32_t ui_h, int32_t ui_stride, int32_t y0, int32_t y1) {
    if (!args_ok(dst, native_w, native_h, src, ui_w, ui_h, ui_stride)) {
        return;
    }
    const size_t dst_stride = (size_t)(native_w / 2);
    const int32_t rows = native_h < ui_w ? native_h : ui_w;
    const int32_t cols = native_w < ui_h ? native_w : ui_h;
    if (y0 < 0) y0 = 0;
    if (y1 > cols - 1) y1 = cols - 1;
    if (y0 > y1) return;
    const int32_t even_end = cols & ~1;
    const int32_t a = y0 & ~1;                          /* whole bytes: start on an even row */
    const int32_t b = (y1 + 2) & ~1;                    /* ... and end after an odd one */
    convert_band_range(dst, dst_stride, rows, src, ui_w, ui_stride, a, b < even_end ? b : even_end);
    if ((cols & 1) && y1 == cols - 1) {
        convert_last_odd(dst, dst_stride, rows, src, ui_w, ui_stride, cols - 1);
    }
}
