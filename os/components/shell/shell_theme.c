/*
 * Mos shell — theme helpers, monochrome inks and the app icon language.
 *
 * docs/DESIGN.md: white paper, black ink, hairlines, inversion for emphasis,
 * small radii. No LVGL theme is relied on — every object is created with
 * lv_obj_remove_style_all() and styled here explicitly.
 */
#include <ctype.h>
#include <string.h>

#include "shell_internal.h"

const lv_font_t* mos_font_small(void) { return &mos_font_16; }
const lv_font_t* mos_font_caption(void) { return &mos_font_24; }
const lv_font_t* mos_font_body(void) { return &mos_font_28; }
const lv_font_t* mos_font_title(void) { return &mos_font_36; }
const lv_font_t* mos_font_icon(void) { return &mos_icon_30; }

const lv_font_t* mos_font_for_size(int32_t px) {
    if (px <= 0) return mos_font_body();
    if (px <= 17) return &mos_font_16;
    if (px <= 21) return &mos_font_20;
    if (px <= 25) return &mos_font_24;
    if (px <= 31) return &mos_font_28;
    return &mos_font_36;
}

lv_obj_t* mos_obj(lv_obj_t* parent) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    return o;
}

lv_obj_t* mos_label(lv_obj_t* parent, const char* text, const lv_font_t* font) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_remove_style_all(l);
    lv_obj_set_style_pad_all(l, 0, 0);
    lv_obj_set_style_text_font(l, font ? font : mos_font_body(), 0);
    lv_obj_set_style_text_color(l, lv_color_black(), 0);
    lv_obj_set_style_text_letter_space(l, 0, 0);
    lv_label_set_text(l, text ? text : "");
    return l;
}

void mos_card_style(lv_obj_t* obj, int32_t radius, int32_t border) {
    lv_obj_set_style_bg_color(obj, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_border_width(obj, border, 0);
    lv_obj_set_style_border_color(obj, lv_color_black(), 0);
    lv_obj_set_style_border_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
}

void mos_tile_style(lv_obj_t* obj, int32_t radius, int32_t border) {
    mos_card_style(obj, radius, border);
}

void mos_invert(lv_obj_t* obj, bool on) {
    lv_obj_set_style_bg_color(obj, on ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_bg_opa(obj, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(obj, lv_color_black(), 0);

    uint32_t child_count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < child_count; ++i) {
        lv_obj_t* child = lv_obj_get_child(obj, (int32_t)i);
        if (!child) continue;
        if (lv_obj_check_type(child, &lv_label_class)) {
            lv_obj_set_style_text_color(child, on ? lv_color_white() : lv_color_black(), 0);
        } else {
            mos_invert(child, false);
        }
    }
}

/* --------------------------------------------------------------- icons --- */

/* Font Awesome 5 free glyphs that exist in assets/mos_icon_30.c. */
#define GLYPH_BOOK     "\xee\x81\x8b" /* U+E04B, book glyph              */
#define GLYPH_PEN      "\xef\x81\x84" /* U+F044 pen-to-square            */
#define GLYPH_GEAR     "\xef\x80\x93" /* U+F013                          */
#define GLYPH_IMAGE    "\xef\x80\xbe" /* U+F03E                          */
#define GLYPH_COMMENT  "\xef\x81\xb5" /* U+F075                          */
#define GLYPH_AI       "\xee\x87\xac" /* U+E1EC microchip-ai             */
#define GLYPH_CLOCK    "\xef\x80\x97" /* U+F017                          */
#define GLYPH_MUSIC    "\xef\x80\x81" /* U+F001                          */
#define GLYPH_GAME     "\xef\x84\x9b" /* U+F11B                          */
#define GLYPH_CALC     "\xef\x87\xac" /* U+F1EC                          */
#define GLYPH_GLOBE    "\xef\x82\xac" /* U+F0AC                          */
#define GLYPH_MAIL     "\xef\x83\xa0" /* U+F0E0                          */
#define GLYPH_USER     "\xef\x80\x87" /* U+F007                          */
#define GLYPH_CAMERA   "\xef\x80\xb0" /* U+F030                          */
#define GLYPH_SUN      "\xef\x86\x85" /* U+F185                          */
#define GLYPH_DOWNLOAD "\xef\x80\x99" /* U+F019                          */
#define GLYPH_HOUSE    "\xef\x80\x95" /* U+F015                          */
#define GLYPH_TRASH    "\xef\x87\xb8" /* U+F1F8                          */
#define GLYPH_KEY      "\xef\x82\x84" /* U+F084                          */
#define GLYPH_SEARCH   "\xef\x80\x82" /* U+F002                          */

static const struct {
    const char* key;
    const char* glyph;
} k_icon_map[] = {
    {"reader", GLYPH_BOOK},   {"book", GLYPH_BOOK},     {"read", GLYPH_BOOK},
    {"note", GLYPH_PEN},      {"write", GLYPH_PEN},     {"edit", GLYPH_PEN},
    {"assist", GLYPH_AI},     {"ai", GLYPH_AI},         {"chat", GLYPH_COMMENT},
    {"message", GLYPH_COMMENT}, {"file", GLYPH_COMMENT},
    {"image", GLYPH_IMAGE},   {"photo", GLYPH_IMAGE},   {"wall", GLYPH_IMAGE},
    {"music", GLYPH_MUSIC},   {"audio", GLYPH_MUSIC},   {"podcast", GLYPH_MUSIC},
    {"game", GLYPH_GAME},     {"clock", GLYPH_CLOCK},   {"alarm", GLYPH_CLOCK},
    {"calc", GLYPH_CALC},     {"browser", GLYPH_GLOBE}, {"web", GLYPH_GLOBE},
    {"net", GLYPH_GLOBE},     {"mail", GLYPH_MAIL},     {"contact", GLYPH_USER},
    {"scanner", GLYPH_BOOK}, {"camera", GLYPH_CAMERA}, {"weather", GLYPH_SUN},   {"download", GLYPH_DOWNLOAD},
    {"store", GLYPH_DOWNLOAD}, {"files", GLYPH_DOWNLOAD}, {"setting", GLYPH_GEAR},
    {"prefs", GLYPH_GEAR},    {"config", GLYPH_GEAR},   {"home", GLYPH_HOUSE},
    {"trash", GLYPH_TRASH},   {"key", GLYPH_KEY},       {"search", GLYPH_SEARCH},
    {"find", GLYPH_SEARCH},
};

static uint32_t first_codepoint(const char* s) {
    if (!s || !s[0]) return 0;
    const unsigned char* p = (const unsigned char*)s;
    if (p[0] < 0x80) return p[0];
    if ((p[0] & 0xE0) == 0xC0) return ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
    if ((p[0] & 0xF0) == 0xE0) {
        return ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    }
    if ((p[0] & 0xF8) == 0xF0) {
        return ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
               ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
    }
    return 0;
}

static bool icon_font_has(const char* glyph) {
    lv_font_glyph_dsc_t dsc;
    uint32_t cp = first_codepoint(glyph);
    if (!cp) return false;
    return lv_font_get_glyph_dsc(mos_font_icon(), &dsc, cp, 0);
}

const char* mos_icon_glyph(const char* id, const char* name) {
    char hay[160];
    int n = 0;
    const char* src[2] = {id, name};
    for (int s = 0; s < 2; ++s) {
        for (const char* p = src[s]; p && *p && n < (int)sizeof(hay) - 1; ++p) {
            hay[n++] = (char)tolower((unsigned char)*p);
        }
        if (n < (int)sizeof(hay) - 1) hay[n++] = ' ';
    }
    hay[n] = '\0';
    for (size_t i = 0; i < sizeof(k_icon_map) / sizeof(k_icon_map[0]); ++i) {
        if (strstr(hay, k_icon_map[i].key) && icon_font_has(k_icon_map[i].glyph)) {
            return k_icon_map[i].glyph;
        }
    }
    return NULL;
}
