/*
 * Mock home screen for the simulator.
 *
 * Geometry follows docs/DESIGN.md (684x1216): status bar 44,
 * widgets at y76/y286, 4-column app grid from y486, page dots at y1036, dock
 * at y1070. Icons are our own line glyphs drawn into 1-bit canvases — no
 * vendor artwork, no LVGL image assets.
 */
#include "sim_home.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sim_api.h"
#include "sim_display.h"
#include "sim_draw.h"

enum {
    GLYPH_BOOK = 1,
    GLYPH_SPARKLE,
    GLYPH_NOTES,
    GLYPH_CLOUD,
    GLYPH_IMAGE,
    GLYPH_GEAR,
};

/* ------------------------------------------------------------------ glyphs */

static void glyph_draw(sim_bits *b, int glyph) {
    const int32_t s = b->w;
    const int32_t c = s / 2;
    switch (glyph) {
        case GLYPH_BOOK: {
            mos_rect_t outer = {2, 2, s - 4, s - 4};
            sim_bits_round_rect(b, outer, 4, 0, 2, false);
            sim_bits_vline(b, s * 34 / 100, 6, s - 12, 0);
            for (int32_t i = 0; i < 3; ++i) {
                int32_t y = 22 + i * 16;
                sim_bits_hline(b, s * 38 / 100, y, s * 36 / 100, 0);
            }
            break;
        }
        case GLYPH_SPARKLE: {
            int32_t arm = s * 12 / 100;
            int32_t inner = s * 22 / 100;
            sim_bits_line(b, c, 4, c + arm, c - inner, 2, 0);
            sim_bits_line(b, c + arm, c - inner, s - 4, c, 2, 0);
            sim_bits_line(b, s - 4, c, c + arm, c + inner, 2, 0);
            sim_bits_line(b, c + arm, c + inner, c, s - 4, 2, 0);
            sim_bits_line(b, c, s - 4, c - arm, c + inner, 2, 0);
            sim_bits_line(b, c - arm, c + inner, 4, c, 2, 0);
            sim_bits_line(b, 4, c, c - arm, c - inner, 2, 0);
            sim_bits_line(b, c - arm, c - inner, c, 4, 2, 0);
            sim_bits_circle(b, c, c, s * 5 / 100, 0, 1, true);
            break;
        }
        case GLYPH_NOTES: {
            for (int32_t i = 0; i < 4; ++i) {
                int32_t y = s * 22 / 100 + i * s * 18 / 100;
                int32_t w = i == 3 ? s * 40 / 100 : s * 56 / 100;
                sim_bits_hline(b, s * 22 / 100, y, w, 0);
                if (i < 3) {
                    sim_bits_hline(b, s * 22 / 100, y + 2, w, 0);
                }
            }
            break;
        }
        case GLYPH_CLOUD: {
            int32_t r = s * 17 / 100;
            sim_bits_circle(b, s * 36 / 100, s * 56 / 100, r, 0, 2, false);
            sim_bits_circle(b, s * 52 / 100, s * 44 / 100, r + 3, 0, 2, false);
            sim_bits_circle(b, s * 66 / 100, s * 57 / 100, r - 1, 0, 2, false);
            sim_bits_hline(b, s * 30 / 100, s * 76 / 100, s * 42 / 100, 0);
            break;
        }
        case GLYPH_IMAGE: {
            mos_rect_t outer = {3, 6, s - 6, s - 12};
            sim_bits_rect(b, outer, 0, 2, false);
            sim_bits_circle(b, s * 30 / 100, s * 32 / 100, s * 7 / 100, 0, 2, false);
            sim_bits_line(b, 6, s - 10, s * 38 / 100, s * 52 / 100, 2, 0);
            sim_bits_line(b, s * 38 / 100, s * 52 / 100, s * 54 / 100, s * 40 / 100, 2, 0);
            sim_bits_line(b, s * 54 / 100, s * 40 / 100, s - 6, s * 62 / 100, 2, 0);
            break;
        }
        case GLYPH_GEAR: {
            sim_bits_circle(b, c, c, s * 28 / 100, 0, 3, false);
            sim_bits_circle(b, c, c, s * 10 / 100, 0, 2, false);
            int32_t inner = s * 30 / 100;
            int32_t outer = s * 40 / 100;
            for (int32_t i = 0; i < 8; ++i) {
                double angle = (double)i * 3.14159265 / 4.0;
                int32_t x0 = c + (int32_t)(cos(angle) * inner);
                int32_t y0 = c + (int32_t)(sin(angle) * inner);
                int32_t x1 = c + (int32_t)(cos(angle) * outer);
                int32_t y1 = c + (int32_t)(sin(angle) * outer);
                sim_bits_line(b, x0, y0, x1, y1, 4, 0);
            }
            break;
        }
        default:
            break;
    }
}

static void icon_create(lv_obj_t *parent, int32_t x, int32_t y, int32_t size, int32_t tile_radius,
                        int32_t glyph_size, int glyph) {
    lv_obj_t *tile = lv_obj_create(parent);
    lv_obj_remove_style_all(tile);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(tile, x, y);
    lv_obj_set_size(tile, size, size);
    lv_obj_set_style_bg_color(tile, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(tile, tile_radius, 0);
    lv_obj_set_style_border_color(tile, lv_color_black(), 0);
    lv_obj_set_style_border_width(tile, 3, 0);

    int32_t stride = sim_bits_stride(glyph_size);
    uint8_t *bits = (uint8_t *)calloc((size_t)stride * (size_t)glyph_size, 1);
    if (bits == NULL) {
        return;
    }
    sim_bits view;
    sim_bits_init(&view, bits, glyph_size, glyph_size, stride);
    sim_bits_clear(&view, 255);
    glyph_draw(&view, glyph);

    uint8_t *ink = (uint8_t *)malloc((size_t)glyph_size * (size_t)glyph_size);
    if (ink == NULL) {
        return;
    }
    sim_bits_to_a8(&view, ink);
    lv_image_dsc_t *dsc = sim_image_dsc_create_a8(ink, glyph_size, glyph_size);
    lv_obj_t *image = lv_image_create(tile);
    lv_image_set_src(image, dsc);
    lv_obj_set_size(image, glyph_size, glyph_size);
    lv_obj_set_style_image_recolor(image, lv_color_black(), 0);
    lv_obj_set_style_image_recolor_opa(image, LV_OPA_COVER, 0);
    lv_obj_center(image);
}

/* ------------------------------------------------------------------ helpers */

static lv_obj_t *mk_box(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h, int32_t radius,
                        int32_t border, bool filled) {
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_bg_color(obj, filled ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(obj, lv_color_black(), 0);
    lv_obj_set_style_border_width(obj, border, 0);
    return obj;
}

static lv_obj_t *mk_text(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, const char *text, int32_t size,
                         lv_text_align_t align) {
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_width(label, w);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, size <= 14   ? &lv_font_montserrat_14
                                        : size <= 16 ? &lv_font_montserrat_16
                                        : size <= 18 ? &lv_font_montserrat_18
                                        : size <= 20 ? &lv_font_montserrat_20
                                        : size <= 22 ? &lv_font_montserrat_22
                                        : size <= 24 ? &lv_font_montserrat_24
                                        : size <= 28 ? &lv_font_montserrat_28
                                        : size <= 32 ? &lv_font_montserrat_32
                                        : size <= 36 ? &lv_font_montserrat_36
                                                     : &lv_font_montserrat_44,
                               0);
    lv_obj_set_style_text_color(label, lv_color_black(), 0);
    lv_obj_set_style_text_align(label, align, 0);
    return label;
}

/* ------------------------------------------------------------------ status */

lv_obj_t *sim_status_bar_create(lv_obj_t *parent, int32_t width) {
    const int32_t height = SIM_STATUS_BAR_HEIGHT;
    int32_t stride = sim_bits_stride(width);
    uint8_t *bits = (uint8_t *)calloc((size_t)stride * (size_t)height, 1);
    if (bits == NULL) {
        return NULL;
    }
    sim_bits view;
    sim_bits_init(&view, bits, width, height, stride);
    sim_bits_clear(&view, 255);

    sim_bits_text(&view, &lv_font_montserrat_24, 40, 4, "9:41", 0);

    /* battery: 44x22 body + tip, 80% filled */
    int32_t bx = width - 40 - 50;
    mos_rect_t body = {bx, 11, 44, 22};
    sim_bits_round_rect(&view, body, 5, 0, 2, false);
    mos_rect_t fill = {bx + 4, 15, 28, 14};
    sim_bits_rect(&view, fill, 0, 1, true);
    mos_rect_t tip = {bx + 47, 17, 4, 10};
    sim_bits_round_rect(&view, tip, 2, 0, 1, true);

    /* wi-fi: dot + three arcs */
    int32_t wx = bx - 34;
    mos_rect_t dot = {wx - 2, 31, 4, 4};
    sim_bits_rect(&view, dot, 0, 1, true);
    for (int32_t i = 0; i < 3; ++i) {
        int32_t radius = 5 + i * 5;
        for (int32_t deg = 215; deg <= 325; deg += 3) {
            double rad = (double)deg * 3.14159265 / 180.0;
            int32_t x = wx + (int32_t)(cos(rad) * radius);
            int32_t y = 32 + (int32_t)(sin(rad) * radius);
            sim_bits_pixel(&view, x, y, 0);
            sim_bits_pixel(&view, x, y + 1, 0);
        }
    }

    uint8_t *ink = (uint8_t *)malloc((size_t)width * (size_t)height);
    if (ink == NULL) {
        return NULL;
    }
    sim_bits_to_a8(&view, ink);
    lv_image_dsc_t *dsc = sim_image_dsc_create_a8(ink, width, height);
    lv_obj_t *image = lv_image_create(parent);
    lv_image_set_src(image, dsc);
    lv_obj_set_size(image, width, height);
    lv_obj_set_style_image_recolor(image, lv_color_black(), 0);
    lv_obj_set_style_image_recolor_opa(image, LV_OPA_COVER, 0);
    lv_obj_set_pos(image, 0, 0);
    return image;
}

/* ------------------------------------------------------------------ home */

void sim_home_create(int32_t width, int32_t height) {
    (void)height;
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    sim_status_bar_create(screen, width);

    lv_obj_t *home = lv_obj_create(screen);
    lv_obj_remove_style_all(home);
    lv_obj_remove_flag(home, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(home, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(home, 0, SIM_STATUS_BAR_HEIGHT);
    lv_obj_set_size(home, width, height - SIM_STATUS_BAR_HEIGHT);

    const int32_t y0 = -SIM_STATUS_BAR_HEIGHT; /* design coordinates are absolute */

    /* ---- reading widget 76..266 */
    lv_obj_t *reading = mk_box(home, 40, y0 + 76, 604, 190, 26, 2, false);
    mk_text(reading, 28, 18, 260, "READING", 16, LV_TEXT_ALIGN_LEFT);
    mk_text(reading, 28, 44, 540, "The Left Hand of Darkness", 24, LV_TEXT_ALIGN_LEFT);
    mk_text(reading, 28, 82, 400, "Chapter 7 / 64%", 18, LV_TEXT_ALIGN_LEFT);
    lv_obj_t *track = mk_box(reading, 28, 118, 548, 14, 7, 1, false);
    (void)track;
    mk_box(reading, 28, 118, 548 * 64 / 100, 14, 7, 0, true);
    mk_text(reading, 28, 146, 300, "18 min left", 16, LV_TEXT_ALIGN_LEFT);

    /* ---- tasks widget 286..436 */
    lv_obj_t *tasks = mk_box(home, 40, y0 + 286, 604, 150, 26, 2, false);
    mk_text(tasks, 28, 16, 200, "TASKS", 16, LV_TEXT_ALIGN_LEFT);
    static const char *k_captions[3] = {"TODAY", "DONE", "PENDING"};
    static const char *k_numbers[3] = {"4", "7", "3"};
    for (int32_t i = 0; i < 3; ++i) {
        mk_text(tasks, 28 + i * 190, 44, 160, k_captions[i], 14, LV_TEXT_ALIGN_LEFT);
        mk_text(tasks, 28 + i * 190, 64, 160, k_numbers[i], 44, LV_TEXT_ALIGN_LEFT);
    }

    /* ---- app grid 486.., 4 cols x 150x168, icon 82 */
    static const struct {
        const char *name;
        int glyph;
    } k_apps[6] = {
        {"Reader", GLYPH_BOOK},   {"Assistant", GLYPH_SPARKLE}, {"Notes", GLYPH_NOTES},
        {"Cloud", GLYPH_CLOUD},   {"Wallpaper", GLYPH_IMAGE},   {"Settings", GLYPH_GEAR},
    };
    for (int32_t i = 0; i < 6; ++i) {
        int32_t col = i % 4;
        int32_t row = i / 4;
        int32_t cell_x = 48 + col * 150;
        int32_t cell_y = y0 + 486 + row * 168;
        icon_create(home, cell_x + 34, cell_y, 82, 24, 58, k_apps[i].glyph);
        mk_text(home, cell_x, cell_y + 90, 150, k_apps[i].name, 18, LV_TEXT_ALIGN_CENTER);
    }

    /* ---- page dots at y 1036 */
    {
        int32_t dot_y = y0 + 1032;
        mk_box(home, 342 - 24 - 6, dot_y, 12, 12, 6, 0, true);
        mk_box(home, 342 - 5, dot_y + 1, 10, 10, 5, 2, false);
        mk_box(home, 342 + 24 - 5, dot_y + 1, 10, 10, 5, 2, false);
    }

    /* ---- dock 32..652, y 1070..1190 */
    lv_obj_t *dock = mk_box(home, 32, y0 + 1070, 620, 120, 38, 2, false);
    static const int k_dock[4] = {GLYPH_BOOK, GLYPH_SPARKLE, GLYPH_NOTES, GLYPH_GEAR};
    for (int32_t i = 0; i < 4; ++i) {
        icon_create(dock, 32 + i * 152, 22, 76, 22, 54, k_dock[i]);
    }
}
