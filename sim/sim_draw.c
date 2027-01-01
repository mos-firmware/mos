/* 1-bit drawing primitives. See sim_draw.h. */
#include "sim_draw.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int32_t sim_bits_stride(int32_t width) {
    return (width + 7) / 8;
}

void sim_bits_init(sim_bits *b, uint8_t *data, int32_t w, int32_t h, int32_t stride) {
    b->bits = data;
    b->w = w;
    b->h = h;
    b->stride = stride > 0 ? stride : sim_bits_stride(w);
}

void sim_bits_pixel(sim_bits *b, int32_t x, int32_t y, uint8_t level) {
    if (x < 0 || y < 0 || x >= b->w || y >= b->h) {
        return;
    }
    uint8_t *p = b->bits + (size_t)y * (size_t)b->stride + (size_t)(x >> 3);
    uint8_t mask = (uint8_t)(0x80u >> (x & 7));
    if (level >= 128) {
        *p |= mask;
    } else {
        *p &= (uint8_t)~mask;
    }
}

uint8_t sim_bits_get(const sim_bits *b, int32_t x, int32_t y) {
    if (x < 0 || y < 0 || x >= b->w || y >= b->h) {
        return 255;
    }
    const uint8_t *p = b->bits + (size_t)y * (size_t)b->stride + (size_t)(x >> 3);
    return (*p & (uint8_t)(0x80u >> (x & 7))) ? 255 : 0;
}

void sim_bits_clear(sim_bits *b, uint8_t level) {
    memset(b->bits, level >= 128 ? 0xFF : 0x00, (size_t)b->stride * (size_t)b->h);
}

void sim_bits_hline(sim_bits *b, int32_t x, int32_t y, int32_t len, uint8_t level) {
    if (y < 0 || y >= b->h || len <= 0) {
        return;
    }
    if (x < 0) {
        len += x;
        x = 0;
    }
    if (x + len > b->w) {
        len = b->w - x;
    }
    if (len <= 0) {
        return;
    }
    uint8_t *row = b->bits + (size_t)y * (size_t)b->stride;
    bool white = level >= 128;
    for (int32_t i = 0; i < len; ++i) {
        int32_t px = x + i;
        uint8_t mask = (uint8_t)(0x80u >> (px & 7));
        if (white) {
            row[px >> 3] |= mask;
        } else {
            row[px >> 3] &= (uint8_t)~mask;
        }
    }
}

void sim_bits_vline(sim_bits *b, int32_t x, int32_t y, int32_t len, uint8_t level) {
    for (int32_t i = 0; i < len; ++i) {
        sim_bits_pixel(b, x, y + i, level);
    }
}

void sim_bits_line(sim_bits *b, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t thickness, uint8_t level) {
    if (thickness < 1) {
        thickness = 1;
    }
    int32_t dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int32_t dy = y1 > y0 ? y1 - y0 : y0 - y1;
    int32_t sx = x0 < x1 ? 1 : -1;
    int32_t sy = y0 < y1 ? 1 : -1;
    int32_t err = dx - dy;
    for (;;) {
        if (thickness == 1) {
            sim_bits_pixel(b, x0, y0, level);
        } else {
            int32_t half = thickness / 2;
            mos_rect_t dot = {x0 - half, y0 - half, thickness, thickness};
            sim_bits_rect(b, dot, level, 1, true);
        }
        if (x0 == x1 && y0 == y1) {
            break;
        }
        int32_t e2 = 2 * err;
        if (e2 > -dy) {
            err -= dy;
            x0 += sx;
        }
        if (e2 < dx) {
            err += dx;
            y0 += sy;
        }
    }
}

void sim_bits_rect(sim_bits *b, mos_rect_t r, uint8_t level, int32_t thickness, bool fill) {
    if (r.w <= 0 || r.h <= 0) {
        return;
    }
    if (thickness < 1) {
        thickness = 1;
    }
    if (fill) {
        for (int32_t y = r.y; y < r.y + r.h; ++y) {
            sim_bits_hline(b, r.x, y, r.w, level);
        }
        return;
    }
    int32_t t = thickness > r.h / 2 ? r.h / 2 : thickness;
    for (int32_t i = 0; i < t; ++i) {
        sim_bits_hline(b, r.x + i, r.y + i, r.w - 2 * i, level);
        sim_bits_hline(b, r.x + i, r.y + r.h - 1 - i, r.w - 2 * i, level);
        sim_bits_vline(b, r.x + i, r.y + i, r.h - 2 * i, level);
        sim_bits_vline(b, r.x + r.w - 1 - i, r.y + i, r.h - 2 * i, level);
    }
}

/* Distance from the rounded-rect boundary, tested per pixel; small areas only. */
static bool round_rect_hit(int32_t px, int32_t py, mos_rect_t r, int32_t radius, int32_t inset) {
    int32_t x0 = r.x + inset, y0 = r.y + inset;
    int32_t x1 = r.x + r.w - 1 - inset, y1 = r.y + r.h - 1 - inset;
    if (px < x0 || py < y0 || px > x1 || py > y1) {
        return false;
    }
    int32_t rad = radius - inset;
    if (rad < 0) {
        rad = 0;
    }
    int32_t cx = px < x0 + rad ? x0 + rad : (px > x1 - rad ? x1 - rad : px);
    int32_t cy = py < y0 + rad ? y0 + rad : (py > y1 - rad ? y1 - rad : py);
    int32_t dx = px - cx, dy = py - cy;
    if (dx == 0 && dy == 0) {
        return true;
    }
    return (dx * dx + dy * dy) <= rad * rad;
}

void sim_bits_round_rect(sim_bits *b, mos_rect_t r, int32_t radius, uint8_t level, int32_t thickness, bool fill) {
    if (r.w <= 0 || r.h <= 0) {
        return;
    }
    if (thickness < 1) {
        thickness = 1;
    }
    if (radius > r.w / 2) {
        radius = r.w / 2;
    }
    if (radius > r.h / 2) {
        radius = r.h / 2;
    }
    for (int32_t y = r.y; y < r.y + r.h; ++y) {
        for (int32_t x = r.x; x < r.x + r.w; ++x) {
            bool in = round_rect_hit(x, y, r, radius, 0);
            if (!in) {
                continue;
            }
            if (!fill && round_rect_hit(x, y, r, radius, thickness)) {
                continue;
            }
            sim_bits_pixel(b, x, y, level);
        }
    }
}

void sim_bits_circle(sim_bits *b, int32_t cx, int32_t cy, int32_t radius, uint8_t level, int32_t thickness,
                     bool fill) {
    if (radius <= 0) {
        return;
    }
    if (thickness < 1) {
        thickness = 1;
    }
    int32_t inner = radius - thickness;
    for (int32_t y = cy - radius; y <= cy + radius; ++y) {
        for (int32_t x = cx - radius; x <= cx + radius; ++x) {
            int32_t dx = x - cx, dy = y - cy;
            int32_t d2 = dx * dx + dy * dy;
            if (d2 > radius * radius) {
                continue;
            }
            if (!fill && d2 < inner * inner) {
                continue;
            }
            sim_bits_pixel(b, x, y, level);
        }
    }
}

/* Minimal UTF-8 decoder: lv_text_encoded_next lives in LVGL's private headers. */
static uint32_t utf8_next(const char *text, uint32_t *index) {
    const unsigned char *p = (const unsigned char *)text + *index;
    uint32_t code = p[0];
    int extra = 0;
    if (code < 0x80) {
        extra = 0;
    } else if ((code & 0xE0) == 0xC0) {
        code &= 0x1F;
        extra = 1;
    } else if ((code & 0xF0) == 0xE0) {
        code &= 0x0F;
        extra = 2;
    } else if ((code & 0xF8) == 0xF0) {
        code &= 0x07;
        extra = 3;
    } else {
        code = '?';
        extra = 0;
    }
    ++*index;
    for (int i = 0; i < extra && p[1 + i] != '\0'; ++i) {
        code = (code << 6) | (uint32_t)(p[1 + i] & 0x3F);
        ++*index;
    }
    return code;
}

/* Blits a raw glyph bitmap (A1/A2/A4/A8) from LVGL's font data.
 * LVGL's font bitmaps are packed continuously (no per-row padding) unless the
 * glyph descriptor carries an explicit stride, so rows must not be assumed
 * byte-aligned. */
static void blit_glyph_raw(sim_bits *b, const lv_font_glyph_dsc_t *g, const uint8_t *data, int32_t gx, int32_t gy,
                           uint8_t level) {
    if (data == NULL || g->box_w == 0 || g->box_h == 0) {
        return;
    }
    int32_t bpp = (int32_t)g->format;
    if (bpp != 1 && bpp != 2 && bpp != 4) {
        bpp = 8;
    }
    const int32_t stride = (int32_t)g->stride;
    const int32_t w = (int32_t)g->box_w;
    const int32_t h = (int32_t)g->box_h;
    const int32_t alpha_max = (1 << bpp) - 1;
    bool white = level >= 128;

    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; ++x) {
            int64_t bit;
            if (bpp == 8) {
                const uint8_t *p = stride > 0 ? data + (int64_t)y * stride + x : data + (int64_t)y * w + x;
                if (*p >= 128) {
                    sim_bits_pixel(b, gx + x, gy + y, white ? 255 : 0);
                }
                continue;
            }
            if (stride > 0) {
                bit = (int64_t)y * stride * 8 + (int64_t)x * bpp;
            } else {
                bit = ((int64_t)y * w + x) * bpp;
            }
            int32_t nshift = (int32_t)(bit & 7);
            uint8_t byte = data[bit >> 3];
            int32_t value = (byte >> (8 - bpp - nshift)) & alpha_max;
            if (value * 2 >= alpha_max + 1 && value > 0) {
                sim_bits_pixel(b, gx + x, gy + y, white ? 255 : 0);
            }
        }
    }
}

void sim_bits_text(sim_bits *b, const lv_font_t *font, int32_t x, int32_t y, const char *text, uint8_t level) {
    if (font == NULL || text == NULL) {
        return;
    }
    int32_t pos_x = x;
    uint32_t index = 0;
    while (text[index] != '\0') {
        uint32_t letter = utf8_next(text, &index);
        if (letter == '\n') {
            continue;
        }
        lv_font_glyph_dsc_t g;
        memset(&g, 0, sizeof(g));
        if (!lv_font_get_glyph_dsc(font, &g, letter, 0)) {
            continue;
        }
        int32_t gy = y + (font->line_height - font->base_line) - g.box_h - g.ofs_y;
        if (g.box_w > 0 && g.box_h > 0) {
            /* Raw bitmap (no draw buffer): this is the format the device's 1-bit
             * blend also consumes, so thresholds match. */
            g.req_raw_bitmap = 1;
            const uint8_t *data = (const uint8_t *)g.resolved_font->get_glyph_bitmap(&g, NULL);
            blit_glyph_raw(b, &g, data, pos_x + g.ofs_x, gy, level);
        }
        pos_x += g.adv_w;
    }
}

int32_t sim_text_width(const lv_font_t *font, const char *text) {
    if (font == NULL || text == NULL) {
        return 0;
    }
    lv_point_t size;
    lv_text_get_size(&size, text, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return size.x;
}

int32_t sim_text_height(const lv_font_t *font) {
    return font != NULL ? font->line_height : 0;
}

void sim_bits_blit(sim_bits *b, const mos_bitmap_t *bitmap, int32_t x, int32_t y, uint8_t threshold) {
    if (bitmap == NULL || bitmap->data == NULL || bitmap->width <= 0 || bitmap->height <= 0) {
        return;
    }
    int32_t stride = bitmap->stride > 0 ? bitmap->stride : (bitmap->width + 7) / 8;
    for (int32_t row = 0; row < bitmap->height; ++row) {
        for (int32_t col = 0; col < bitmap->width; ++col) {
            uint8_t value = 0;
            if (bitmap->format == MOS_FMT_I1) {
                const uint8_t *p = bitmap->data + (size_t)row * (size_t)stride + (size_t)(col >> 3);
                value = (*p & (0x80u >> (col & 7))) ? 255 : 0;
            } else if (bitmap->format == MOS_FMT_L8) {
                value = bitmap->data[(size_t)row * (size_t)stride + (size_t)col];
            } else {
                const uint8_t *p = bitmap->data + ((size_t)row * (size_t)stride) + (size_t)col * 2;
                uint16_t rgb = (uint16_t)(p[0] | (p[1] << 8));
                uint8_t r = (uint8_t)((rgb >> 11) & 0x1F), g = (uint8_t)((rgb >> 5) & 0x3F),
                        bl = (uint8_t)(rgb & 0x1F);
                value = (uint8_t)((r * 255 / 31 + g * 255 / 63 + bl * 255 / 31) / 3);
            }
            sim_bits_pixel(b, x + col, y + row, value >= threshold ? 255 : 0);
        }
    }
}

void sim_bits_to_a8(const sim_bits *b, uint8_t *a8) {
    if (b == NULL || a8 == NULL) {
        return;
    }
    for (int32_t y = 0; y < b->h; ++y) {
        const uint8_t *row = b->bits + (size_t)y * (size_t)b->stride;
        uint8_t *out = a8 + (size_t)y * (size_t)b->w;
        for (int32_t x = 0; x < b->w; ++x) {
            /* ink (bit 0) -> opaque black; white -> transparent */
            out[x] = (row[x >> 3] & (uint8_t)(0x80u >> (x & 7))) ? 0 : 255;
        }
    }
}

lv_image_dsc_t *sim_image_dsc_create_a8(uint8_t *a8, int32_t w, int32_t h) {
    if (a8 == NULL || w <= 0 || h <= 0) {
        return NULL;
    }
    lv_image_dsc_t *dsc = (lv_image_dsc_t *)calloc(1, sizeof(*dsc));
    if (dsc == NULL) {
        return NULL;
    }
    dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc->header.cf = LV_COLOR_FORMAT_A8;
    dsc->header.w = (uint32_t)w;
    dsc->header.h = (uint32_t)h;
    dsc->header.stride = (uint32_t)w;
    dsc->data_size = (uint32_t)(w * h);
    dsc->data = a8;
    return dsc;
}
