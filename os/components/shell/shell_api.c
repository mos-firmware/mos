/*
 * Mos shell — the "ui", "text" and "canvas" groups of the ABI 2 table
 * (sdk/include/mos_api.h).
 *
 * The shell owns every widget; apps get opaque handles that are LVGL objects
 * with a small mos_widget_t attached as user_data. Callbacks run on the UI
 * task, which is where LVGL may be used. All entry points take the shell lock
 * so an app task that calls them by mistake still cannot corrupt LVGL state.
 *
 * Not in this file (owned by other workstreams, left NULL): storage, system,
 * tasks, network. On-screen keyboard and SD fonts are phase-2 items and are
 * reported rather than faked.
 */
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "mos_services.h"
#include "shell_internal.h"

static const char* TAG = "mos_shell";

/* Aux payloads referenced by widget_deleted_cb(); full definitions below. */
struct canvas {
    lv_obj_t* obj;
    uint8_t* buf;
    int32_t w, h;
    uint32_t stride;
};

struct mos_image {
    lv_image_dsc_t dsc;
    uint8_t* data;
};

typedef struct canvas canvas_t;
typedef struct mos_image mos_image_t;

/* --------------------------------------------------------------- widgets -- */

typedef enum {
    KIND_GENERIC = 0,
    KIND_BUTTON,
    KIND_TEXTAREA,
    KIND_LIST,
    KIND_CANVAS,
    KIND_IMAGE,
} widget_kind_t;

typedef struct {
    widget_kind_t kind;
    mos_event_cb cb;
    void* ctx;
    void* aux;         /* canvas_t*, mos_image_t* */
    uint32_t max_bytes;
    bool multiline;    /* text area: text_area_ex(MOS_TEXT_MULTILINE) */
    bool limiting;     /* text area: truncating, ignore nested events */
    int32_t rows;      /* list */
    int32_t row_index; /* list click payload (ABI 2.1: const int32_t*) */
    int32_t width;     /* list width, captured at creation */
    int32_t touch_x, touch_y;
} mos_widget_t;

static struct mos_api s_api;
static char s_language[16] = "en";

/* One on-screen keyboard, owned by the shell (show_keyboard()). */
static lv_obj_t* s_kb_ta;
static lv_obj_t* s_kb_saved_ta; /* text area whose height we shortened */
static lv_coord_t s_kb_saved_h;
#if LV_USE_KEYBOARD
static lv_obj_t* s_kb;
static bool s_kb_drawn;
#endif
static void keyboard_hide(void);
static void api_show_keyboard(void* host, void* widget, bool show);

static void widget_deleted_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target(e);
    mos_widget_t* w = lv_obj_get_user_data(obj);
    if (s_kb_ta == obj) {
        /* The bound text area is going away: drop every reference before it is
         * freed, and take the keyboard with it. */
        s_kb_ta = NULL;
        if (s_kb_saved_ta == obj) s_kb_saved_ta = NULL;
        keyboard_hide();
    }
    if (!w) return;
    if (w->aux) {
        if (w->kind == KIND_CANVAS) {
            canvas_t* c = (canvas_t*)w->aux;
            if (c->buf) lv_free(c->buf);
            lv_free(c); /* the lv_canvas object itself is deleted by LVGL */
        } else if (w->kind == KIND_IMAGE) {
            mos_image_t* img = (mos_image_t*)w->aux;
            if (img->data) lv_free(img->data);
            lv_free(img);
        }
    }
    lv_free(w);
    lv_obj_set_user_data(obj, NULL);
}

static mos_widget_t* wrap(lv_obj_t* obj, widget_kind_t kind, mos_event_cb cb, void* ctx) {
    mos_widget_t* w = lv_malloc(sizeof(*w));
    if (!w) return NULL;
    memset(w, 0, sizeof(*w));
    w->kind = kind;
    w->cb = cb;
    w->ctx = ctx;
    lv_obj_set_user_data(obj, w);
    lv_obj_add_event_cb(obj, widget_deleted_cb, LV_EVENT_DELETE, NULL);
    return w;
}

static mos_widget_t* unwrap(void* handle) {
    lv_obj_t* obj = (lv_obj_t*)handle;
    if (!obj) return NULL;
    return (mos_widget_t*)lv_obj_get_user_data(obj);
}

static lv_obj_t* parent_or_root(void* parent) {
    return parent ? (lv_obj_t*)parent : mos_shell_app_root();
}

static const lv_font_t* font_or_body(const void* font) {
    return font ? (const lv_font_t*)font : mos_font_body();
}

/* -------------------------------------------------------------- events --- */

static void ev_click(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target(e);
    mos_widget_t* w = unwrap(obj);
    if (w && w->cb) w->cb(obj, MOS_EVENT_CLICK, NULL, w->ctx);
}

static uint32_t utf8_encode(uint32_t cp, char* out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static void ev_key(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target(e);
    mos_widget_t* w = unwrap(obj);
    if (!w || !w->cb) return;
    const uint32_t k = lv_event_get_key(e);
    mos_key_event_t ke;
    memset(&ke, 0, sizeof(ke));
    static char ch[8];
    switch (k) {
        case LV_KEY_ENTER: ke.key = MOS_KEY_ENTER; break;
        case LV_KEY_ESC: ke.key = MOS_KEY_ESC; break;
        case LV_KEY_BACKSPACE: ke.key = MOS_KEY_BACKSPACE; break;
        case LV_KEY_NEXT: ke.key = MOS_KEY_TAB; break;
        case LV_KEY_LEFT: ke.key = MOS_KEY_LEFT; break;
        case LV_KEY_RIGHT: ke.key = MOS_KEY_RIGHT; break;
        case LV_KEY_UP: ke.key = MOS_KEY_UP; break;
        case LV_KEY_DOWN: ke.key = MOS_KEY_DOWN; break;
        case LV_KEY_HOME: ke.key = MOS_KEY_HOME; break;
        case LV_KEY_END: ke.key = MOS_KEY_END; break;
        case LV_KEY_PREV: ke.key = MOS_KEY_PAGEUP; break;
        case LV_KEY_DEL: ke.key = MOS_KEY_DELETE; break;
        default:
            if (k >= 0x20) {
                memset(ch, 0, sizeof(ch));
                utf8_encode(k, ch);
                ke.key = MOS_KEY_CHAR;
                ke.text = ch;
            } else {
                return;
            }
            break;
    }
    w->cb(obj, MOS_EVENT_KEY, &ke, w->ctx);
}

static void attach_common(lv_obj_t* obj, mos_widget_t* w, bool focusable) {
    if (!w) return;
    lv_obj_add_event_cb(obj, ev_key, LV_EVENT_KEY, NULL);
    if (focusable && mos_input_app_group()) lv_group_add_obj(mos_input_app_group(), obj);
}

/* ---------------------------------------------------------------- labels -- */

static void* api_root(void* host) {
    (void)host;
    return mos_shell_app_root();
}

static void* api_label(void* host, void* parent, mos_rect_t rect, const char* text) {
    (void)host;
    lv_obj_t* obj = mos_label(parent_or_root(parent), text ? text : "", mos_font_body());
    lv_obj_set_pos(obj, rect.x, rect.y);
    if (rect.w > 0) lv_obj_set_width(obj, rect.w);
    if (rect.h > 0) lv_obj_set_height(obj, rect.h);
    lv_label_set_long_mode(obj, LV_LABEL_LONG_MODE_WRAP);
    wrap(obj, KIND_GENERIC, NULL, NULL);
    return obj;
}

static void* api_button(void* host, void* parent, mos_rect_t rect, const char* text, mos_event_cb cb,
                        void* context) {
    (void)host;
    lv_obj_t* obj = mos_obj(parent_or_root(parent));
    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_obj_set_size(obj, rect.w > 0 ? rect.w : 160, rect.h > 0 ? rect.h : 60);
    mos_card_style(obj, MOS_TILE_R, 1);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* l = mos_label(obj, text ? text : "", mos_font_body());
    lv_obj_center(l);

    mos_widget_t* w = wrap(obj, KIND_BUTTON, cb, context);
    lv_obj_add_event_cb(obj, ev_click, LV_EVENT_CLICKED, NULL);
    attach_common(obj, w, true);
    return obj;
}

/* Text area event bridging to ABI events. */
static int32_t bytes_to_chars(const char* s, int32_t byte_off);
static int32_t chars_to_bytes(const char* s, int32_t chars);

static void ta_enforce_max_bytes(lv_obj_t* obj, mos_widget_t* w) {
    if (!w || w->max_bytes == 0) return;
    const char* text = lv_textarea_get_text(obj);
    const size_t len = text ? strlen(text) : 0;
    if (len <= w->max_bytes) return;

    /* Cut at the cap, then back up to a UTF-8 boundary so no character is split. */
    size_t cut = w->max_bytes;
    while (cut > 0 && (((unsigned char)text[cut]) & 0xC0) == 0x80) cut--;
    char* buf = lv_malloc(cut + 1);
    if (!buf) return;
    memcpy(buf, text, cut);
    buf[cut] = '\0';

    w->limiting = true;
    lv_textarea_set_text(obj, buf); /* fires VALUE_CHANGED; ta_changed_cb ignores it */
    lv_textarea_set_cursor_pos(obj, bytes_to_chars(buf, (int32_t)cut));
    w->limiting = false;
    lv_free(buf);
}

static void ta_changed_cb(lv_event_t* e) {
    lv_obj_t* o = lv_event_get_target(e);
    mos_widget_t* w = unwrap(o);
    if (!w || w->limiting) return;
    ta_enforce_max_bytes(o, w);
    if (w->cb) w->cb(o, MOS_EVENT_CHANGED, NULL, w->ctx);
}

static void ta_submit_cb(lv_event_t* e) {
    lv_obj_t* o = lv_event_get_target(e);
    mos_widget_t* w = unwrap(o);
    keyboard_hide();
    if (w && w->cb) w->cb(o, MOS_EVENT_SUBMIT, NULL, w->ctx);
}

static void ta_cancel_cb(lv_event_t* e) {
    lv_obj_t* o = lv_event_get_target(e);
    mos_widget_t* w = unwrap(o);
    keyboard_hide();
    if (w && w->cb) w->cb(o, MOS_EVENT_BLUR, NULL, w->ctx);
}

static bool ble_keyboard_connected(void) {
    /* Stub until the BLE HID service (docs/KNOWN-ISSUES.md) exists. */
    return false;
}

static void ta_focus_cb(lv_event_t* e) {
    lv_obj_t* o = lv_event_get_target(e);
    mos_widget_t* w = unwrap(o);
    if (w && w->cb) w->cb(o, MOS_EVENT_FOCUS, NULL, w->ctx);
    if (!ble_keyboard_connected()) {
        api_show_keyboard(NULL, o, true);
    }
}

static void ta_blur_cb(lv_event_t* e) {
    lv_obj_t* o = lv_event_get_target(e);
    mos_widget_t* w = unwrap(o);
    if (w && w->cb) w->cb(o, MOS_EVENT_BLUR, NULL, w->ctx);
    if (s_kb_ta == o) {
        api_show_keyboard(NULL, o, false);
    }
}

/* One style for both field kinds: white paper, black ink, 2 px frame, inverted
 * caret. Scroll animations are off because the panel is e-ink. */
static void text_area_style(lv_obj_t* obj) {
    lv_obj_set_style_bg_color(obj, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, 10, 0);
    lv_obj_set_style_border_width(obj, 2, 0);
    lv_obj_set_style_border_color(obj, lv_color_black(), 0);
    lv_obj_set_style_text_color(obj, lv_color_black(), 0);
    lv_obj_set_style_text_font(obj, mos_font_body(), 0);
    lv_obj_set_style_pad_hor(obj, 10, 0);
    lv_obj_set_style_bg_color(obj, lv_color_black(), LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, LV_PART_CURSOR);
    lv_obj_set_style_text_color(obj, lv_color_white(), LV_PART_CURSOR);
    lv_obj_set_style_anim_duration(obj, 0, LV_PART_CURSOR); /* no blink on e-ink */
    lv_obj_set_style_width(obj, 2, LV_PART_CURSOR);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_set_style_anim_duration(obj, 0, 0); /* follow the caret without animating */
}

static lv_obj_t* text_area_create(void* parent, mos_rect_t rect, const char* text, uint32_t max_bytes,
                                  bool multiline, mos_event_cb cb, void* context) {
    lv_obj_t* obj = lv_textarea_create(parent_or_root(parent));

    /* Text areas are multi-line by default; say so before the size is set,
     * because lv_textarea_set_one_line(false) drops a locally set height. */
    if (multiline) lv_textarea_set_one_line(obj, false);

    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_obj_set_size(obj, rect.w > 0 ? rect.w : 300, rect.h > 0 ? rect.h : (multiline ? 240 : 60));
    text_area_style(obj);
    /* The constructor starts a caret blink before the style is applied; remove
     * it so the cursor is static (no periodic repaints on e-ink). */
    lv_anim_delete(obj, NULL);

    if (multiline) {
        /* Wrap is LVGL's default for a multi-line text area (label long mode WRAP);
         * MOS_TEXT_WRAP only documents the expectation. Scroll vertically, never
         * sideways, so a long document reads like a page. */
        lv_obj_set_scroll_dir(obj, LV_DIR_VER);
        lv_obj_set_style_pad_ver(obj, 10, 0);
        /* No lv_textarea_set_max_length() here: it counts characters and makes
         * set_text() insert one character at a time (and fire an event each),
         * which is unusable for a document. The byte cap below is enforced once
         * per edit instead. */
    } else {
        /* One-line fields keep the old behaviour: content height, LVGL max length. */
        lv_textarea_set_one_line(obj, true);
        if (max_bytes > 0) lv_textarea_set_max_length(obj, max_bytes);
    }

    char* clipped = NULL;
    if (max_bytes > 0 && text && strlen(text) > max_bytes) {
        size_t cut = max_bytes;
        while (cut > 0 && (((unsigned char)text[cut]) & 0xC0) == 0x80) cut--;
        clipped = lv_malloc(cut + 1);
        if (clipped) {
            memcpy(clipped, text, cut);
            clipped[cut] = '\0';
            text = clipped;
        }
    }
    if (text) lv_textarea_set_text(obj, text);
    if (clipped) lv_free(clipped);

    mos_widget_t* w = wrap(obj, KIND_TEXTAREA, cb, context);
    if (w) {
        w->max_bytes = max_bytes;
        w->multiline = multiline;
    }
    lv_obj_add_event_cb(obj, ta_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(obj, ta_submit_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(obj, ta_cancel_cb, LV_EVENT_CANCEL, NULL);
    lv_obj_add_event_cb(obj, ta_focus_cb, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(obj, ta_blur_cb, LV_EVENT_DEFOCUSED, NULL);
    attach_common(obj, w, true);
    return obj;
}

static void* api_text_area(void* host, void* parent, mos_rect_t rect, const char* text, uint32_t max_bytes,
                           mos_event_cb cb, void* context) {
    (void)host;
    return text_area_create(parent, rect, text, max_bytes, false, cb, context);
}

/* ABI 2.2: the same field with layout flags. */
static void* api_text_area_ex(void* host, void* parent, mos_rect_t rect, const char* text, uint32_t max_bytes,
                              uint32_t flags, mos_event_cb cb, void* context) {
    (void)host;
    const bool multiline = (flags & MOS_TEXT_MULTILINE) != 0;
    return text_area_create(parent, rect, text, max_bytes, multiline, cb, context);
}

/* --------------------------------------------------------------- list ---- */

static void list_row_cb(lv_event_t* e) {
    lv_obj_t* row = lv_event_get_target(e);
    lv_obj_t* list = lv_obj_get_parent(row);
    mos_widget_t* w = unwrap(list);
    if (!w || !w->cb) return;
    /* ABI 2.1: the row index is passed as const int32_t*, valid for the call. */
    w->row_index = (int32_t)(intptr_t)lv_obj_get_user_data(row);
    w->cb(list, MOS_EVENT_CLICK, &w->row_index, w->ctx);
}

static void* api_list(void* host, void* parent, mos_rect_t rect, mos_event_cb cb, void* context) {
    (void)host;
    lv_obj_t* obj = mos_obj(parent_or_root(parent));
    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_obj_set_size(obj, rect.w > 0 ? rect.w : 400, rect.h > 0 ? rect.h : 300);
    mos_card_style(obj, MOS_CARD_R, 1);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(obj, LV_DIR_VER);
    lv_obj_set_style_pad_ver(obj, 8, 0);
    mos_widget_t* w = wrap(obj, KIND_LIST, cb, context);
    if (w) w->width = rect.w > 0 ? rect.w : 400;
    attach_common(obj, w, false);
    return obj;
}

static int32_t api_list_row_add(void* host, void* list_handle, const char* text) {
    (void)host;
    lv_obj_t* list = (lv_obj_t*)list_handle;
    mos_widget_t* w = unwrap(list);
    if (!list || !w) return MOS_ERR_INVALID;

    const int32_t index = w->rows++;
    const int32_t width = (w->width > 0 ? w->width : 400) - 4;
    lv_obj_t* row = mos_obj(list);
    lv_obj_set_pos(row, 2, 8 + index * 58);
    lv_obj_set_size(row, width, 58);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(row, (void*)(intptr_t)index);

    lv_obj_t* l = mos_label(row, text ? text : "", mos_font_body());
    lv_obj_set_pos(l, 16, 18);
    lv_obj_set_width(l, width - 32);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);

    lv_obj_t* line = mos_obj(row);
    lv_obj_set_pos(line, 16, 57);
    lv_obj_set_size(line, width - 32, 1);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);

    lv_obj_add_event_cb(row, list_row_cb, LV_EVENT_CLICKED, NULL);
    return index;
}

/* -------------------------------------------------------------- images --- */

#define MOS_BITMAP_MAX_SIDE 4096 /* 4096 x 4096 L8 = 16 MiB, far under 2^32 */

static const uint8_t kBayer4[4][4] = {
    {0, 8, 2, 10},
    {12, 4, 14, 6},
    {3, 11, 1, 9},
    {15, 7, 13, 5},
};

static uint8_t luma565(uint16_t v) {
    const uint32_t r = (uint32_t)((v >> 11) & 0x1F) * 255u / 31u;
    const uint32_t g = (uint32_t)((v >> 5) & 0x3F) * 255u / 63u;
    const uint32_t b = (uint32_t)(v & 0x1F) * 255u / 31u;
    return (uint8_t)((r * 54u + g * 183u + b * 19u) >> 8);
}

/* Build an LVGL image descriptor from an app bitmap. I1 and L8 are copied
 * as-is (row strides normalised); RGB565 is converted to L8 with a 4x4 order
 * dither so photos keep their tone on a 1-bit panel. */
static bool image_from_bitmap(const mos_bitmap_t* bmp, mos_image_t* out) {
    if (!bmp || !bmp->data || bmp->width <= 0 || bmp->height <= 0) return false;
    /* Bound app-supplied sizes so stride * height cannot wrap into a short
     * allocation; no canvas image needs more than this. */
    if (bmp->width > MOS_BITMAP_MAX_SIDE || bmp->height > MOS_BITMAP_MAX_SIDE) return false;
    memset(out, 0, sizeof(*out));

    if (bmp->format == MOS_FMT_I1) {
        const uint32_t stride = lv_draw_buf_width_to_stride((uint32_t)bmp->width, LV_COLOR_FORMAT_I1);
        const uint32_t pal = (uint32_t)LV_COLOR_INDEXED_PALETTE_SIZE(LV_COLOR_FORMAT_I1) * sizeof(lv_color32_t);
        const uint32_t size = pal + stride * (uint32_t)bmp->height;
        out->data = lv_malloc(size);
        if (!out->data) return false;
        /* palette: index 0 = black, index 1 = white (matches the ABI order) */
        lv_color32_t* palette = (lv_color32_t*)out->data;
        palette[0] = (lv_color32_t){0, 0, 0, 0xFF};
        palette[1] = (lv_color32_t){0xFF, 0xFF, 0xFF, 0xFF};
        const uint32_t row_bytes = ((uint32_t)bmp->width + 7u) / 8u;
        const int32_t src_stride = bmp->stride > 0 ? bmp->stride : (int32_t)row_bytes;
        for (int32_t y = 0; y < bmp->height; ++y) {
            memcpy(out->data + pal + (uint32_t)y * stride, bmp->data + (uint32_t)y * (uint32_t)src_stride,
                   row_bytes);
        }
        out->dsc.header.cf = LV_COLOR_FORMAT_I1;
        out->dsc.header.stride = stride;
        out->dsc.data_size = size;
    } else {
        const uint32_t stride = lv_draw_buf_width_to_stride((uint32_t)bmp->width, LV_COLOR_FORMAT_L8);
        const uint32_t size = stride * (uint32_t)bmp->height;
        out->data = lv_malloc(size);
        if (!out->data) return false;
        if (bmp->format == MOS_FMT_L8) {
            const int32_t src_stride = bmp->stride > 0 ? bmp->stride : bmp->width;
            for (int32_t y = 0; y < bmp->height; ++y) {
                memcpy(out->data + (uint32_t)y * stride, bmp->data + (uint32_t)y * (uint32_t)src_stride,
                       (size_t)bmp->width);
            }
        } else if (bmp->format == MOS_FMT_RGB565) {
            const int32_t src_stride = bmp->stride > 0 ? bmp->stride : bmp->width * 2;
            for (int32_t y = 0; y < bmp->height; ++y) {
                const uint8_t* srow = bmp->data + (uint32_t)y * (uint32_t)src_stride;
                uint8_t* drow = out->data + (uint32_t)y * stride;
                for (int32_t x = 0; x < bmp->width; ++x) {
                    uint16_t v;
                    memcpy(&v, srow + x * 2, sizeof(v));
                    const uint8_t l = luma565(v);
                    const int32_t t = (kBayer4[y & 3][x & 3] + 1) * 16;
                    drow[x] = (l > t) ? 0xFF : 0x00;
                }
            }
        } else {
            lv_free(out->data);
            out->data = NULL;
            return false;
        }
        out->dsc.header.cf = LV_COLOR_FORMAT_L8;
        out->dsc.header.stride = stride;
        out->dsc.data_size = size;
    }

    out->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    out->dsc.header.w = (uint32_t)bmp->width;
    out->dsc.header.h = (uint32_t)bmp->height;
    out->dsc.header.flags = 0;
    out->dsc.data = out->data;
    return true;
}

static void* api_image(void* host, void* parent, mos_rect_t rect, const mos_bitmap_t* bitmap) {
    (void)host;
    mos_image_t* img = lv_malloc(sizeof(*img));
    if (!img) return NULL;
    if (!image_from_bitmap(bitmap, img)) {
        lv_free(img);
        return NULL;
    }
    lv_obj_t* obj = lv_image_create(parent_or_root(parent));
    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_image_set_src(obj, &img->dsc);

    mos_widget_t* w = wrap(obj, KIND_IMAGE, NULL, NULL);
    if (w) w->aux = img;
    attach_common(obj, w, false);
    return obj;
}

/* -------------------------------------------------------------- canvas --- */

static canvas_t* canvas_of(void* handle) {
    mos_widget_t* w = unwrap(handle);
    if (!w || w->kind != KIND_CANVAS) return NULL;
    return (canvas_t*)w->aux;
}

static inline void canvas_put(canvas_t* c, int32_t x, int32_t y, uint8_t level) {
    if (!c || x < 0 || y < 0 || x >= c->w || y >= c->h) return;
    c->buf[(uint32_t)y * c->stride + (uint32_t)x] = level;
}

static void canvas_touch_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target(e);
    mos_widget_t* w = unwrap(obj);
    if (!w || !w->cb) return;
    lv_indev_t* indev = lv_indev_active();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);

    /* ABI 2.1: phase and host time are part of the event itself. */
    mos_touch_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.x = p.x - coords.x1;
    ev.y = p.y - coords.y1;
    ev.fingers = 1;
    ev.time_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);

    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        w->touch_x = ev.x;
        w->touch_y = ev.y;
        ev.phase = MOS_TOUCH_DOWN;
    } else if (code == LV_EVENT_PRESSING) {
        ev.phase = MOS_TOUCH_MOVE;
    } else {
        ev.phase = MOS_TOUCH_UP;
    }
    ev.start_x = w->touch_x;
    ev.start_y = w->touch_y;
    w->cb(obj, MOS_EVENT_TOUCH, &ev, w->ctx);
}

static void* api_canvas(void* host, void* parent, mos_rect_t rect, mos_event_cb cb, void* context) {
    (void)host;
#if LV_USE_CANVAS
    if (rect.w <= 0 || rect.h <= 0) return NULL;
    lv_obj_t* obj = lv_canvas_create(parent_or_root(parent));
    const uint32_t stride = lv_draw_buf_width_to_stride((uint32_t)rect.w, LV_COLOR_FORMAT_L8);
    uint8_t* buf = heap_caps_malloc(stride * (uint32_t)rect.h, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = heap_caps_malloc(stride * (uint32_t)rect.h, MALLOC_CAP_8BIT);
    if (!buf) {
        lv_obj_delete(obj);
        return NULL;
    }
    memset(buf, 0xFF, stride * (uint32_t)rect.h);
    lv_canvas_set_buffer(obj, buf, rect.w, rect.h, LV_COLOR_FORMAT_L8);
    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_obj_set_size(obj, rect.w, rect.h);
    /* Canvas inherits image defaults. The app owns its gestures; a callback
     * makes this canvas an input surface, rather than a decorative image. */
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    if (cb) lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    else lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);

    canvas_t* c = lv_malloc(sizeof(*c));
    if (!c) {
        lv_free(buf);
        lv_obj_delete(obj);
        return NULL;
    }
    c->obj = obj;
    c->buf = buf;
    c->w = rect.w;
    c->h = rect.h;
    c->stride = stride;

    mos_widget_t* w = wrap(obj, KIND_CANVAS, cb, context);
    if (w) w->aux = c;
    lv_obj_add_event_cb(obj, canvas_touch_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(obj, canvas_touch_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(obj, canvas_touch_cb, LV_EVENT_RELEASED, NULL);
    attach_common(obj, w, cb != NULL);
    return obj;
#else
    (void)parent;
    (void)rect;
    (void)cb;
    (void)context;
    ESP_LOGW(TAG, "canvas(): LV_USE_CANVAS is off in this build");
    return NULL;
#endif
}

/* ------------------------------------------------------------ widget ops -- */

/* Buttons are containers. LVGL label functions access fields past the
 * end of a plain lv_obj_t, so always resolve and check the caption. */
static lv_obj_t* widget_label(lv_obj_t* obj) {
    if (!obj) return NULL;
    if (lv_obj_check_type(obj, &lv_label_class)) return obj;
    mos_widget_t* w = unwrap(obj);
    if (!w || w->kind != KIND_BUTTON || !lv_obj_get_child_count(obj)) return NULL;
    lv_obj_t* child = lv_obj_get_child(obj, 0);
    return child && lv_obj_check_type(child, &lv_label_class) ? child : NULL;
}

static void api_set_text(void* host, void* widget, const char* text) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj) return;
    if (lv_obj_check_type(obj, &lv_textarea_class)) {
        lv_textarea_set_text(obj, text ? text : "");
    } else {
        lv_obj_t* label = widget_label(obj);
        if (label) lv_label_set_text(label, text ? text : "");
    }
}

static const char* api_get_text(void* host, void* widget) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj) return "";
    if (lv_obj_check_type(obj, &lv_textarea_class)) return lv_textarea_get_text(obj);
    lv_obj_t* label = widget_label(obj);
    return label ? lv_label_get_text(label) : "";
}

static void api_set_style(void* host, void* widget, const mos_style_t* style) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj || !style) return;
    if (style->font_size > 0) lv_obj_set_style_text_font(obj, mos_font_for_size(style->font_size), 0);
    if (style->align >= MOS_ALIGN_LEFT && style->align <= MOS_ALIGN_RIGHT) {
        const lv_text_align_t align = style->align == MOS_ALIGN_CENTER  ? LV_TEXT_ALIGN_CENTER
                                      : style->align == MOS_ALIGN_RIGHT ? LV_TEXT_ALIGN_RIGHT
                                                                        : LV_TEXT_ALIGN_LEFT;
        lv_obj_set_style_text_align(obj, align, 0);
    }
    if (style->radius >= 0) lv_obj_set_style_radius(obj, style->radius, 0);
    if (style->border >= 0) {
        lv_obj_set_style_border_width(obj, style->border, 0);
        lv_obj_set_style_border_color(obj, lv_color_black(), 0);
    }
    lv_obj_set_style_bg_color(obj, style->filled ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_bg_opa(obj, style->filled ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(obj, style->filled ? lv_color_white() : lv_color_black(), 0);
    lv_obj_t* label = widget_label(obj);
    if (label && label != obj) {
        if (style->font_size > 0) lv_obj_set_style_text_font(label, mos_font_for_size(style->font_size), 0);
        lv_obj_set_style_text_color(label, style->filled ? lv_color_white() : lv_color_black(), 0);
    }
}

static void api_set_enabled(void* host, void* widget, bool enabled) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj) return;
    if (enabled) {
        lv_obj_clear_state(obj, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(obj, LV_STATE_DISABLED);
    }
}

static void api_set_visible(void* host, void* widget, bool visible) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj) return;
    if (visible) {
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

static void api_set_rect(void* host, void* widget, mos_rect_t rect) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj) return;
    lv_obj_set_pos(obj, rect.x, rect.y);
    if (rect.w > 0) lv_obj_set_width(obj, rect.w);
    if (rect.h > 0) lv_obj_set_height(obj, rect.h);
}

static void api_clear(void* host, void* widget) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (obj) lv_obj_clean(obj);
}

static void api_destroy(void* host, void* widget) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (obj) lv_obj_delete(obj);
}

static void api_invalidate(void* host, void* widget) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (obj) {
        lv_obj_invalidate(obj);
    } else {
        mos_display_request_full();
        lv_obj_invalidate(lv_screen_active());
    }
}

/* -------------------------------------------------------- text area edit -- */

/* Byte offset -> LVGL character index. An offset inside a character rounds down
 * to that character's start, so set_cursor never lands mid-sequence. */
static int32_t bytes_to_chars(const char* s, int32_t byte_off) {
    if (!s || byte_off <= 0) return 0;
    int32_t chars = 0;
    int32_t i = 0;
    for (; i < byte_off && s[i]; ++i) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) chars++;
    }
    /* i == byte_off means the offset was inside the text: if it points at a
     * continuation byte, the character it belongs to starts one index earlier. */
    if (i == byte_off && ((unsigned char)s[i] & 0xC0) == 0x80) chars--;
    return chars < 0 ? 0 : chars;
}

/* LVGL character index -> byte offset of that character's first byte (the end
 * of the text when the index is past the last character). */
static int32_t chars_to_bytes(const char* s, int32_t chars) {
    if (!s || chars <= 0) return 0;
    int32_t c = 0;
    int32_t i = 0;
    while (s[i]) {
        if (c == chars) break;
        i++;
        while (s[i] && (((unsigned char)s[i]) & 0xC0) == 0x80) i++;
        c++;
    }
    return i;
}

static int32_t api_get_cursor(void* host, void* widget) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj || !lv_obj_check_type(obj, &lv_textarea_class)) return 0;
    const char* text = lv_textarea_get_text(obj);
    return chars_to_bytes(text, (int32_t)lv_textarea_get_cursor_pos(obj));
}

static void api_set_cursor(void* host, void* widget, int32_t byte_offset) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj || !lv_obj_check_type(obj, &lv_textarea_class)) return;
    const char* text = lv_textarea_get_text(obj);
    lv_textarea_set_cursor_pos(obj, bytes_to_chars(text, byte_offset < 0 ? 0 : byte_offset));
}

static void api_insert_text(void* host, void* widget, int32_t byte_offset, const char* text) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj || !text || !lv_obj_check_type(obj, &lv_textarea_class)) return;
    api_set_cursor(host, widget, byte_offset);
    lv_textarea_add_text(obj, text);
}

static void api_replace_text(void* host, void* widget, int32_t start, int32_t end, const char* text) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj || !text || !lv_obj_check_type(obj, &lv_textarea_class)) return;
    const char* old = lv_textarea_get_text(obj);
    const int32_t len = (int32_t)strlen(old);
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (end < start) end = start;
    /* Byte offsets inside a character round down to the character start, so a
     * mis-computed range can never split UTF-8. */
    while (start > 0 && (((unsigned char)old[start]) & 0xC0) == 0x80) start--;
    while (end > start && (((unsigned char)old[end]) & 0xC0) == 0x80) end--;
    const int32_t add = (int32_t)strlen(text);
    const int32_t total = len - (end - start) + add;
    char* buf = lv_malloc((size_t)total + 1);
    if (!buf) return;
    memcpy(buf, old, (size_t)start);
    memcpy(buf + start, text, (size_t)add);
    memcpy(buf + start + add, old + end, (size_t)(len - end));
    buf[total] = '\0';
    lv_textarea_set_text(obj, buf);
    lv_textarea_set_cursor_pos(obj, bytes_to_chars(buf, start + add));
    lv_free(buf);
}

static void api_focus(void* host, void* widget) {
    (void)host;
    lv_obj_t* obj = (lv_obj_t*)widget;
    if (!obj) return;
    lv_group_t* g = mos_input_app_group();
    if (g) lv_group_focus_obj(obj);
}

/* ------------------------------------------------------- on-screen keyboard -- */

/* ABI show_keyboard(): one shell-owned lv_keyboard, created on the app root so
 * it is full width and flush with the bottom edge, as the last child so it draws
 * over app content. The text area it is bound to is shortened so the caret stays
 * above the keys (restored on hide); if the text area is nested deeper the
 * keyboard only overlays it. Showing it for another field rebinds the same
 * keyboard. ✓ sends MOS_EVENT_SUBMIT, ✕ hides it and sends MOS_EVENT_BLUR. */

#define MOS_KB_GAP        8

#if LV_USE_KEYBOARD
static void keyboard_drawn_cb(lv_event_t* e) {
    if (lv_event_get_target(e) == s_kb) s_kb_drawn = true;
}

static void keyboard_removed(void) {
    /* A transient focus change can create and hide a keyboard before it
     * ever renders. Only clear key outlines when it actually drew. */
    if (s_kb_drawn) mos_display_request_full();
    s_kb_drawn = false;
    s_kb = NULL;
}
#endif

static void keyboard_deleted_cb(lv_event_t* e) {
#if LV_USE_KEYBOARD
    if (s_kb == lv_event_get_target(e)) keyboard_removed();
#else
    (void)e;
#endif
}

#if LV_USE_KEYBOARD
static void keyboard_place(lv_obj_t* kb) {
    lv_obj_t* p = lv_obj_get_parent(kb);
    int32_t pw = p ? lv_obj_get_width(p) : s_api.width;
    int32_t ph = p ? lv_obj_get_height(p) : s_api.height;
    if (pw <= 0) pw = s_api.width > 0 ? s_api.width : 684;
    if (ph <= 0) ph = s_api.height > 0 ? s_api.height : 1172;
    lv_obj_set_size(kb, pw, mos_keyboard_height(ph));
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
}
#endif /* LV_USE_KEYBOARD */

/* Shorten the text area to end above the keyboard. Only when both are children
 * of the same object (the usual full-page app), so the coordinates compare. */
static void keyboard_take_space(lv_obj_t* ta, lv_obj_t* kb) {
    if (!ta || !kb || s_kb_saved_ta) return;
    lv_obj_t* parent = lv_obj_get_parent(kb);
    if (lv_obj_get_parent(ta) != parent) return;
    lv_obj_update_layout(parent); /* coords are otherwise stale until the next refresh */
    const lv_coord_t kb_top = lv_obj_get_height(parent) - lv_obj_get_height(kb);
    const lv_coord_t ta_y = lv_obj_get_y(ta);
    lv_coord_t h = kb_top - MOS_KB_GAP - ta_y;
    if (h < 80) h = 80;
    const lv_coord_t old_h = lv_obj_get_height(ta);
    if (h >= old_h) return;
    s_kb_saved_ta = ta;
    s_kb_saved_h = old_h;
    lv_obj_set_height(ta, h);

    /* The text area's viewport changed: run its own scroll-to-caret again so a
     * caret that was at the bottom edge is now visible above the keyboard. */
    const int32_t pos = lv_textarea_get_cursor_pos(ta);
    if (pos > 0) {
        lv_textarea_set_cursor_pos(ta, 0);
        lv_textarea_set_cursor_pos(ta, pos);
    }
}

static void keyboard_give_space(void) {
    if (s_kb_saved_ta) {
        lv_obj_set_height(s_kb_saved_ta, s_kb_saved_h);
        s_kb_saved_ta = NULL;
    }
}

static void keyboard_hide(void) {
#if LV_USE_KEYBOARD
    if (s_kb) {
        lv_obj_t* kb = s_kb;
        keyboard_removed();
        s_kb_ta = NULL;
        /* Delete later: hide is usually called from the keyboard's own key
         * event and LVGL keeps using the button matrix after the callback. */
        lv_obj_add_flag(kb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_delete_async(kb);
    }
#endif
    s_kb_ta = NULL;
    keyboard_give_space();
}

static void api_show_keyboard(void* host, void* widget, bool show) {
    (void)host;
#if LV_USE_KEYBOARD
    lv_obj_t* ta = (lv_obj_t*)widget;
    if (!show) {
        keyboard_hide();
        return;
    }
    if (!ta || !lv_obj_check_type(ta, &lv_textarea_class)) return;

    if (s_kb && s_kb_ta == ta) { /* already open for this field */
        lv_obj_move_foreground(s_kb);
        return;
    }

    lv_obj_t* parent = mos_shell_app_root();
    if (!parent) parent = lv_obj_get_parent(ta);
    if (!parent) return;

    if (!s_kb) {
        s_kb = mos_keyboard_create(parent);
        if (!s_kb) return;
        lv_obj_add_event_cb(s_kb, keyboard_deleted_cb, LV_EVENT_DELETE, NULL);
        lv_obj_add_event_cb(s_kb, keyboard_drawn_cb, LV_EVENT_DRAW_MAIN, NULL);
    } else if (lv_obj_get_parent(s_kb) != parent) {
        lv_obj_set_parent(s_kb, parent);
    }

    if (s_kb_saved_ta && s_kb_saved_ta != ta) keyboard_give_space();
    s_kb_ta = ta;
    lv_keyboard_set_textarea(s_kb, ta);
    keyboard_place(s_kb);
    lv_obj_move_foreground(s_kb);
    keyboard_take_space(ta, s_kb);
    lv_obj_scroll_to_view(ta, LV_ANIM_OFF);
    lv_obj_invalidate(s_kb);
    lv_obj_invalidate(ta);
#else
    (void)widget;
    (void)show;
    static bool warned;
    if (!warned) {
        warned = true;
        ESP_LOGW(TAG, "show_keyboard(): LV_USE_KEYBOARD is off in this build");
    }
#endif
}

/* -------------------------------------------------------------- dialogs -- */

static void api_dialog_message(void* host, const char* title, const char* text, mos_event_cb cb, void* context) {
    (void)host;
    mos_ui_dialog(title, text, false, cb, context);
}

static void api_dialog_confirm(void* host, const char* title, const char* text, mos_event_cb cb, void* context) {
    (void)host;
    mos_ui_dialog(title, text, true, cb, context);
}

static void api_toast(void* host, const char* text) {
    (void)host;
    mos_ui_toast(text);
}

/* ----------------------------------------------------------------- text -- */

/* Enumerated text families. The ABI takes (family, size), so sizes are not
 * separate families: font_load("Montserrat", 18) picks the nearest bundled
 * face. Must stay in sync with font_load()/assets/README.md. */
static const char* const k_font_families[] = {
    "Montserrat", /* 16/20/24/28/36 px bundled */
};
#define MOS_FONT_FAMILY_COUNT ((int32_t)(sizeof(k_font_families) / sizeof(k_font_families[0])))

/* Decoding SD TrueType/OpenType files needs the font service (FreeType). Until
 * it is wired, a `fonts/x.ttf` query can be *located* but not loaded, and
 * font_available() answers honestly: false, with one log line. Flip this to 1
 * together with the loader; the rest of the path plumbing already exists. */
#define MOS_SHELL_HAVE_TTF_LOADER 0

static char ascii_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

static bool ci_equal(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (ascii_lower(*a) != ascii_lower(*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool ci_starts_with(const char* s, const char* prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (ascii_lower(*s) != ascii_lower(*prefix)) return false;
        s++;
        prefix++;
    }
    return true;
}

static bool name_is_path(const char* name) {
    return name && (strchr(name, '/') || strchr(name, '\\') || strchr(name, ':') || strchr(name, '.'));
}

/* Resolve an app-supplied font path against the SD root and check it exists.
 * `fonts/Bitter.ttf` and `/sd/fonts/Bitter.ttf` both work. */
static bool sd_font_exists(const char* path) {
    if (!path || !path[0] || !mos_hal_sd_ready()) return false;
    const char* root = mos_hal_sd_root();
    char full[300];
    if (path[0] == '/') {
        snprintf(full, sizeof(full), "%s", path);
    } else {
        snprintf(full, sizeof(full), "%s/%s", root ? root : "", path);
    }
    FILE* f = fopen(full, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

static const lv_font_t* font_by_family(const char* name, int32_t size) {
    if (!name || !name[0]) return mos_font_for_size(size);
    if (ci_equal(name, "Montserrat 16")) return &mos_font_16;
    if (ci_equal(name, "Montserrat 20")) return &mos_font_20;
    if (ci_equal(name, "Montserrat 24")) return &mos_font_24;
    if (ci_equal(name, "Montserrat 28")) return &mos_font_28;
    if (ci_equal(name, "Montserrat 36")) return &mos_font_36;
    if (ci_equal(name, "Mos Icons 30") || ci_equal(name, "Mos Icons")) return &mos_icon_30;
    if (ci_starts_with(name, "Montserrat")) return mos_font_for_size(size);
    return NULL;
}

static const void* api_font_load(void* host, const char* name_or_path, int32_t size) {
    (void)host;
    if (name_is_path(name_or_path)) {
        if (sd_font_exists(name_or_path)) {
            static bool warned;
            if (!warned) {
                warned = true;
                ESP_LOGW(TAG, "font file %s found but TTF/OTF decoding is not wired yet", name_or_path);
            }
        }
        return NULL; /* NULL = host default face */
    }
    if (!name_or_path || !name_or_path[0] || ci_equal(name_or_path, "default") ||
        ci_equal(name_or_path, "sans") || ci_equal(name_or_path, "System")) {
        return mos_font_for_size(size);
    }
    return font_by_family(name_or_path, size);
}

static void api_font_free(void* host, const void* font) {
    (void)host;
    (void)font; /* built-in fonts are static */
}

static int32_t api_font_count(void* host) {
    (void)host;
    return MOS_FONT_FAMILY_COUNT;
}

static const char* api_font_name(void* host, int32_t index) {
    (void)host;
    if (index < 0 || index >= MOS_FONT_FAMILY_COUNT) return NULL;
    return k_font_families[index];
}

static bool api_font_available(void* host, const char* name) {
    (void)host;
    if (!name || !name[0]) return true; /* the default face is always there */
    if (ci_equal(name, "default") || ci_equal(name, "sans") || ci_equal(name, "System")) return true;
    if (font_by_family(name, 0) != NULL) return true;

    if (name_is_path(name)) {
        const bool present = sd_font_exists(name);
#if MOS_SHELL_HAVE_TTF_LOADER
        return present;
#else
        if (present) {
            static bool warned;
            if (!warned) {
                warned = true;
                ESP_LOGW(TAG, "font file %s exists on SD; no TTF loader in this build", name);
            }
        }
        return false;
#endif
    }
    /* Serif/reading families (Bitter, Lexend, Literata, ...) are not bundled. */
    return false;
}

static void api_text_measure(void* host, const void* font, const char* text, int32_t max_width, int32_t* w,
                             int32_t* h) {
    (void)host;
    lv_point_t size = {0, 0};
    lv_text_get_size(&size, text ? text : "", font_or_body(font), 0, 0,
                     max_width > 0 ? max_width : LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (w) *w = size.x;
    if (h) *h = size.y;
}

/* ABI 2.1: breaks at `width`; '\n' always ends a line; line_offsets[i] is the
 * byte offset where line i starts. Returns the lines written (<= max_lines), or
 * the total needed when line_offsets is NULL. */
static int32_t api_text_wrap(void* host, const void* font, const char* text, int32_t width,
                             int32_t* line_offsets, int32_t max_lines) {
    (void)host;
    if (!text || !text[0] || width <= 0) return 0;
    if (!line_offsets) max_lines = 0x7FFFFFFF; /* count only */

    const lv_font_t* f = font_or_body(font);
    const int32_t len = (int32_t)strlen(text);
    char scratch[512];
    int32_t lines = 0;
    int32_t start = 0;

    while (start < len && lines < max_lines) {
        int32_t hard = start;
        while (hard < len && text[hard] != '\n') hard++;

        int32_t fit = start;
        int32_t last_space = -1;
        for (int32_t i = start; i < hard; ++i) {
            const int32_t n = i - start + 1;
            if (n >= (int32_t)sizeof(scratch)) break;
            memcpy(scratch, text + start, (size_t)n);
            scratch[n] = '\0';
            lv_point_t sz;
            lv_text_get_size(&sz, scratch, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            if (sz.x <= width) {
                fit = i + 1;
                if (text[i] == ' ') last_space = i;
            } else {
                break;
            }
        }
        if (fit < hard && last_space >= start) fit = last_space + 1;
        if (fit <= start) fit = start + 1; /* always make progress (one char) */

        if (line_offsets) line_offsets[lines] = start;
        lines++;
        start = fit;
        if (start < len && text[start] == '\n') start++;
    }
    return lines;
}

/* ------------------------------------------------------- display refresh -- */

/* ABI 2.1: applies to the next commit — record the mode, do not repaint. */
static void api_display_refresh(void* host, uint32_t mode) {
    (void)host;
    mos_hal_refresh_t hal;
    switch (mode) {
        case MOS_REFRESH_FULL: hal = MOS_HAL_REFRESH_FULL; break;
        case MOS_REFRESH_FAST: hal = MOS_HAL_REFRESH_FAST; break;
        case MOS_REFRESH_CLEAN: hal = MOS_HAL_REFRESH_CLEAN; break;
        case MOS_REFRESH_PARTIAL:
        default: hal = MOS_HAL_REFRESH_PARTIAL; break;
    }
    /* Apps may call this from a background task (e.g. a game loop); take
     * the same recursive lock the UI task holds around LVGL/display state. */
    mos_display_lock();
    mos_display_set_refresh_mode(hal);
    mos_display_unlock();
}


/* --------------------------------------------------------------- canvas -- */

static void api_canvas_clear(void* host, void* canvas, uint8_t level) {
    (void)host;
    canvas_t* c = canvas_of(canvas);
    if (!c) return;
    mos_display_lock();
    memset(c->buf, level, (size_t)c->stride * (size_t)c->h);
    mos_display_unlock();
}

static void api_canvas_pixel(void* host, void* canvas, int32_t x, int32_t y, uint8_t level) {
    (void)host;
    mos_display_lock();
    canvas_put(canvas_of(canvas), x, y, level);
    mos_display_unlock();
}

static void api_canvas_line(void* host, void* canvas, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                            uint8_t level) {
    (void)host;
    canvas_t* c = canvas_of(canvas);
    if (!c) return;
    mos_display_lock();
    int32_t dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int32_t dy = y1 > y0 ? y1 - y0 : y0 - y1;
    const int32_t sx = x0 < x1 ? 1 : -1;
    const int32_t sy = y0 < y1 ? 1 : -1;
    int32_t err = dx - dy;
    for (;;) {
        canvas_put(c, x0, y0, level);
        if (x0 == x1 && y0 == y1) break;
        const int32_t e2 = err * 2;
        if (e2 > -dy) {
            err -= dy;
            x0 += sx;
        }
        if (e2 < dx) {
            err += dx;
            y0 += sy;
        }
    }
    mos_display_unlock();
}

static void api_canvas_rect(void* host, void* canvas, mos_rect_t rect, uint8_t level, int32_t thickness,
                            bool fill) {
    (void)host;
    canvas_t* c = canvas_of(canvas);
    if (!c) return;
    if (thickness < 1) thickness = 1;
    const int32_t x1 = rect.x + rect.w - 1;
    const int32_t y1 = rect.y + rect.h - 1;
    mos_display_lock();
    if (fill) {
        for (int32_t y = rect.y; y <= y1; ++y)
            for (int32_t x = rect.x; x <= x1; ++x) canvas_put(c, x, y, level);
        mos_display_unlock();
        return;
    }
    for (int32_t t = 0; t < thickness; ++t) {
        for (int32_t x = rect.x; x <= x1; ++x) {
            canvas_put(c, x, rect.y + t, level);
            canvas_put(c, x, y1 - t, level);
        }
        for (int32_t y = rect.y; y <= y1; ++y) {
            canvas_put(c, rect.x + t, y, level);
            canvas_put(c, x1 - t, y, level);
        }
    }
    mos_display_unlock();
}

/* ABI 2.1: (x, y) is the top-left of the first line box, which is exactly what
 * lv_draw_label() consumes (it starts at area->y1 and adds line_height per
 * line). The area is clipped to the canvas so long lines do not overrun. */
static void api_canvas_text(void* host, void* canvas, const void* font, int32_t x, int32_t y, const char* text,
                            uint8_t level) {
    (void)host;
#if LV_USE_CANVAS
    canvas_t* c = canvas_of(canvas);
    if (!c || !text) return;
    mos_display_lock();
    lv_layer_t layer;
    lv_canvas_init_layer(c->obj, &layer);

    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.font = font_or_body(font);
    dsc.color = lv_color_make(level, level, level);
    dsc.text = text;

    lv_area_t area;
    area.x1 = x;
    area.y1 = y;
    area.x2 = c->w - 1;
    area.y2 = c->h - 1;
    lv_draw_label(&layer, &dsc, &area);
    lv_canvas_finish_layer(c->obj, &layer);
    mos_display_unlock();
#else
    (void)canvas;
    (void)font;
    (void)x;
    (void)y;
    (void)text;
    (void)level;
#endif
}

static void api_canvas_blit(void* host, void* canvas, const mos_bitmap_t* bitmap, int32_t x, int32_t y,
                            uint8_t threshold) {
    (void)host;
    canvas_t* c = canvas_of(canvas);
    if (!c || !bitmap || !bitmap->data) return;
    const int32_t bw = bitmap->width;
    const int32_t bh = bitmap->height;
    const int32_t src_stride = bitmap->stride > 0 ? bitmap->stride : 0;
    mos_display_lock();

    for (int32_t row = 0; row < bh; ++row) {
        const int32_t ty = y + row;
        if (ty < 0 || ty >= c->h) continue;
        for (int32_t col = 0; col < bw; ++col) {
            const int32_t tx = x + col;
            if (tx < 0 || tx >= c->w) continue;
            uint8_t level = 0xFF;
            if (bitmap->format == MOS_FMT_I1) {
                const int32_t st = src_stride > 0 ? src_stride : (bw + 7) / 8;
                const uint8_t byte = bitmap->data[(uint32_t)row * (uint32_t)st + (uint32_t)(col >> 3)];
                level = (byte & (uint8_t)(0x80u >> (col & 7))) ? 0xFF : 0x00;
            } else if (bitmap->format == MOS_FMT_L8) {
                const int32_t st = src_stride > 0 ? src_stride : bw;
                level = bitmap->data[(uint32_t)row * (uint32_t)st + (uint32_t)col];
            } else if (bitmap->format == MOS_FMT_RGB565) {
                const int32_t st = src_stride > 0 ? src_stride : bw * 2;
                uint16_t v;
                memcpy(&v, bitmap->data + (uint32_t)row * (uint32_t)st + (uint32_t)col * 2, sizeof(v));
                level = luma565(v);
            } else {
                mos_display_unlock();
                return;
            }
            if (threshold > 0) level = (level >= threshold) ? 0xFF : 0x00;
            canvas_put(c, tx, ty, level);
        }
    }
    mos_display_unlock();
}

/* One commit per frame: mark the canvas dirty and let the UI task render and
 * submit at the end of the current round (never flush the panel from here, so
 * a burst of commits still costs one waveform). */
static void api_canvas_commit(void* host, void* canvas) {
    (void)host;
    canvas_t* c = canvas_of(canvas);
    if (!c) return;
    mos_display_lock();
    lv_obj_invalidate(c->obj);
    mos_display_unlock();
}

/* ----------------------------------------------------------------- init -- */

void mos_shell_abi_init(void) {
    memset(&s_api, 0, sizeof(s_api));
    s_api.abi_version = MOS_ABI_VERSION;
    s_api.struct_size = (uint32_t)sizeof(struct mos_api);
    s_api.caps = MOS_CAP_UI | MOS_CAP_CANVAS | MOS_CAP_FONTS | MOS_CAP_TOUCH | MOS_CAP_KEYBOARD | MOS_CAP_DIALOGS;

    const char* lang = mos_svc_language();
    snprintf(s_language, sizeof(s_language), "%s", lang && lang[0] ? lang : "en");
    s_api.language = s_language;

    int32_t w = 684, h = 1216;
    mos_hal_display_size(&w, &h);
    s_api.width = w;
    s_api.height = h - MOS_SB_H;
    s_api.host_context = NULL;

    s_api.root = api_root;
    s_api.label = api_label;
    s_api.button = api_button;
    s_api.text_area = api_text_area;
    s_api.list = api_list;
    s_api.list_row_add = api_list_row_add;
    s_api.image = api_image;
    s_api.canvas = api_canvas;
    s_api.set_text = api_set_text;
    s_api.get_text = api_get_text;
    s_api.set_style = api_set_style;
    s_api.set_enabled = api_set_enabled;
    s_api.set_visible = api_set_visible;
    s_api.set_rect = api_set_rect;
    s_api.clear = api_clear;
    s_api.destroy = api_destroy;
    s_api.invalidate = api_invalidate;
    s_api.get_cursor = api_get_cursor;
    s_api.set_cursor = api_set_cursor;
    s_api.insert_text = api_insert_text;
    s_api.replace_text = api_replace_text;
    s_api.focus = api_focus;
    s_api.show_keyboard = api_show_keyboard;
    s_api.dialog_message = api_dialog_message;
    s_api.dialog_confirm = api_dialog_confirm;
    s_api.toast = api_toast;

    s_api.font_load = api_font_load;
    s_api.font_free = api_font_free;
    s_api.text_measure = api_text_measure;
    s_api.text_wrap = api_text_wrap;
    s_api.font_count = api_font_count;
    s_api.font_name = api_font_name;
    s_api.font_available = api_font_available;

    s_api.canvas_clear = api_canvas_clear;
    s_api.canvas_pixel = api_canvas_pixel;
    s_api.canvas_line = api_canvas_line;
    s_api.canvas_rect = api_canvas_rect;
    s_api.canvas_text = api_canvas_text;
    s_api.canvas_blit = api_canvas_blit;
    s_api.canvas_commit = api_canvas_commit;

    /* ABI 2.1 append: waveform requests from the app. */
    s_api.display_refresh = api_display_refresh;

    /* ABI 2.2 append: text area with layout flags. */
    s_api.text_area_ex = api_text_area_ex;

    ESP_LOGI(TAG, "abi ui group: %ux%u, caps 0x%llx, fonts %d", (unsigned)s_api.width, (unsigned)s_api.height,
             (unsigned long long)s_api.caps, (int)MOS_FONT_FAMILY_COUNT);
}

const struct mos_api* mos_shell_abi_group(void) { return &s_api; }
