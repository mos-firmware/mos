/*
 * Host implementation of the Mos app ABI (struct mos_api) on top of LVGL.
 *
 * Widget handles are LVGL objects with a sim_widget attached as user data.
 * Callbacks fire in the same places the firmware fires them; storage is a real
 * directory under --data; settings live in settings.ini at the data root.
 */
#include "sim_api.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <lvgl.h>

#include "sim_display.h"
#include "sim_draw.h"

/* P1-09 portable SDK-only civil/snapshot math helper. */
#include "mos_time_math.h"

/* ------------------------------------------------------------------ types */

enum {
    SIM_LABEL = 1,
    SIM_BUTTON,
    SIM_TEXTAREA,
    SIM_LIST,
    SIM_ROW,
    SIM_CANVAS,
    SIM_IMAGE,
    SIM_CONTAINER,
    SIM_DIALOG,
    SIM_TOAST,
};

typedef struct {
    lv_obj_t *obj;
    int kind;
    mos_event_cb cb;
    void *ctx;
    lv_obj_t *text_obj; /* label inside a button, or the label itself */
    uint8_t *bits;      /* canvas/image backing store */
    uint8_t *ink;       /* A8 presentation buffer (255 = ink) */
    lv_image_dsc_t *dsc;
    int32_t w, h;
    int32_t index;      /* list row index */
} sim_widget;

typedef struct {
    FILE *handle;
} sim_file;

typedef struct {
    pthread_t thread;
    void (*fn)(void *);
    void *arg;
} sim_task;

/* ------------------------------------------------------------------ state */

static struct mos_api g_api;
static void *g_root;
static char g_app_dir[512];
static char g_settings_path[512];
static char g_shared_dir[512];
static uint32_t g_calls;
static bool g_exit;
static lv_obj_t *g_focus;
static lv_obj_t *g_toast;
static lv_obj_t *g_dialog;
static lv_indev_t *g_pointer;
static lv_indev_t *g_keypad;

static lv_point_t g_pointer_pos;
static bool g_pointer_down;

static int64_t g_time_base;
static int64_t g_sleep_ms;

static const lv_font_t *font_for_size(int32_t size);

/* ------------------------------------------------------------------ utils */

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int64_t g_start_ms;

static void log_call(const char *name) {
    ++g_calls;
    if (getenv("MOS_SIM_VERBOSE") != NULL) {
        printf("  api: %s\n", name);
    }
}

uint32_t sim_api_call_count(void) {
    return g_calls;
}

bool sim_exit_requested(void) {
    return g_exit;
}

static bool make_dirs(const char *path) {
    char tmp[520];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static bool safe_rel(const char *rel) {
    if (rel == NULL || rel[0] == '\0') {
        return false;
    }
    if (rel[0] == '/' || rel[0] == '\\') {
        return false;
    }
    if (strstr(rel, "..") != NULL) {
        return false;
    }
    return true;
}

static bool join_path(const char *base, const char *rel, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s/%s", base, rel);
    return n > 0 && (size_t)n < cap;
}

/* ------------------------------------------------------------------ widgets */

static sim_widget *widget_new(lv_obj_t *obj, int kind, mos_event_cb cb, void *ctx) {
    sim_widget *w = (sim_widget *)calloc(1, sizeof(*w));
    if (w == NULL) {
        return NULL;
    }
    w->obj = obj;
    w->kind = kind;
    w->cb = cb;
    w->ctx = ctx;
    lv_obj_set_user_data(obj, w);
    return w;
}

static sim_widget *widget_get(void *obj) {
    return obj != NULL ? (sim_widget *)lv_obj_get_user_data((lv_obj_t *)obj) : NULL;
}

static void emit(sim_widget *w, mos_event_t event, void *data) {
    if (w != NULL && w->cb != NULL) {
        w->cb((void *)w->obj, event, data, w->ctx);
    }
}

static void object_event_cb(lv_event_t *e) {
    lv_obj_t *obj = lv_event_get_target(e);
    sim_widget *w = widget_get(obj);
    if (w == NULL) {
        return;
    }
    lv_event_code_t code = lv_event_get_code(e);
    switch (code) {
        case LV_EVENT_CLICKED:
            /* ABI 2.1: list clicks carry the row index as `const int32_t*`. */
            emit(w, MOS_EVENT_CLICK, w->kind == SIM_ROW ? (void *)&w->index : NULL);
            break;
        case LV_EVENT_VALUE_CHANGED:
            emit(w, MOS_EVENT_CHANGED, NULL);
            break;
        case LV_EVENT_READY:
            emit(w, MOS_EVENT_SUBMIT, NULL);
            break;
        case LV_EVENT_FOCUSED:
            g_focus = obj;
            emit(w, MOS_EVENT_FOCUS, NULL);
            break;
        case LV_EVENT_DEFOCUSED:
            if (g_focus == obj) {
                g_focus = NULL;
            }
            emit(w, MOS_EVENT_BLUR, NULL);
            break;
        case LV_EVENT_PRESSED:
        case LV_EVENT_PRESSING:
        case LV_EVENT_RELEASED:
            if (w->kind == SIM_CANVAS && w->cb != NULL) {
                lv_point_t p = {0, 0};
                lv_indev_t *indev = lv_indev_active();
                if (indev != NULL) {
                    lv_indev_get_point(indev, &p);
                }
                lv_area_t a;
                lv_obj_get_coords(obj, &a);
                /* ABI 2.1 carries the phase and a monotonic timestamp inside the
                 * event struct itself, so apps can tell a tap from a drag. */
                mos_touch_event_t touch;
                touch.phase = code == LV_EVENT_PRESSED    ? MOS_TOUCH_DOWN
                              : code == LV_EVENT_RELEASED ? MOS_TOUCH_UP
                                                          : MOS_TOUCH_MOVE;
                touch.x = p.x - a.x1;
                touch.y = p.y - a.y1;
                touch.start_x = touch.x;
                touch.start_y = touch.y;
                touch.fingers = 1;
                touch.time_ms = (uint32_t)now_ms();
                w->cb((void *)obj, MOS_EVENT_TOUCH, &touch, w->ctx);
            }
            break;
        case LV_EVENT_DELETE:
            emit(w, MOS_EVENT_DELETE, NULL);
            if (g_focus == obj) {
                g_focus = NULL;
            }
            if (g_dialog == obj) {
                g_dialog = NULL;
            }
            if (g_toast == obj) {
                g_toast = NULL;
            }
            free(w->bits);
            free(w->ink);
            free(w->dsc);
            free(w);
            lv_obj_set_user_data(obj, NULL);
            break;
        default:
            break;
    }
}

static lv_obj_t *widget_base(void *parent) {
    return parent != NULL ? (lv_obj_t *)parent : (lv_obj_t *)g_root;
}

static void apply_base_style(lv_obj_t *obj) {
    lv_obj_set_style_bg_color(obj, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(obj, lv_color_black(), 0);
    lv_obj_set_style_text_color(obj, lv_color_black(), 0);
    lv_obj_set_style_text_font(obj, font_for_size(20), 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

/* ------------------------------------------------------------------ fonts */

static const lv_font_t *font_for_size(int32_t size) {
    if (size <= 0) {
        return &lv_font_montserrat_20;
    }
    if (size <= 15) return &lv_font_montserrat_14;
    if (size <= 17) return &lv_font_montserrat_16;
    if (size <= 19) return &lv_font_montserrat_18;
    if (size <= 21) return &lv_font_montserrat_20;
    if (size <= 23) return &lv_font_montserrat_22;
    if (size <= 25) return &lv_font_montserrat_24;
    if (size <= 27) return &lv_font_montserrat_26;
    if (size <= 29) return &lv_font_montserrat_28;
    if (size <= 31) return &lv_font_montserrat_30;
    if (size <= 33) return &lv_font_montserrat_32;
    if (size <= 35) return &lv_font_montserrat_34;
    if (size <= 38) return &lv_font_montserrat_36;
    if (size <= 42) return &lv_font_montserrat_40;
    if (size <= 46) return &lv_font_montserrat_44;
    return &lv_font_montserrat_48;
}

/* ------------------------------------------------------------------ ui ops */

static void *host_root(void *host) {
    (void)host;
    log_call("root");
    return g_root;
}

static void *host_label(void *host, void *parent, mos_rect_t rect, const char *text) {
    (void)host;
    log_call("label");
    lv_obj_t *obj = lv_label_create(widget_base(parent));
    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_obj_set_size(obj, rect.w, rect.h);
    lv_label_set_long_mode(obj, LV_LABEL_LONG_WRAP);
    lv_label_set_text(obj, text != NULL ? text : "");
    lv_obj_set_style_text_font(obj, font_for_size(20), 0);
    lv_obj_set_style_text_color(obj, lv_color_black(), 0);
    lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_add_event_cb(obj, object_event_cb, LV_EVENT_ALL, NULL);
    sim_widget *w = widget_new(obj, SIM_LABEL, NULL, NULL);
    if (w != NULL) {
        w->text_obj = obj;
    }
    return obj;
}

static void *host_button(void *host, void *parent, mos_rect_t rect, const char *text, mos_event_cb cb,
                         void *context) {
    (void)host;
    log_call("button");
    lv_obj_t *obj = lv_button_create(widget_base(parent));
    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_obj_set_size(obj, rect.w, rect.h);
    apply_base_style(obj);
    lv_obj_set_style_radius(obj, 10, 0);
    lv_obj_set_style_border_width(obj, 2, 0);

    lv_obj_t *label = lv_label_create(obj);
    lv_label_set_text(label, text != NULL ? text : "");
    lv_obj_set_style_text_font(label, font_for_size(20), 0);
    lv_obj_set_style_text_color(label, lv_color_black(), 0);
    lv_obj_center(label);

    lv_obj_add_event_cb(obj, object_event_cb, LV_EVENT_ALL, NULL);
    sim_widget *w = widget_new(obj, SIM_BUTTON, cb, context);
    if (w != NULL) {
        w->text_obj = label;
    }
    return obj;
}

static void *host_text_area(void *host, void *parent, mos_rect_t rect, const char *text, uint32_t max_bytes,
                            mos_event_cb cb, void *context) {
    (void)host;
    log_call("text_area");
    lv_obj_t *obj = lv_textarea_create(widget_base(parent));
    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_obj_set_size(obj, rect.w, rect.h);
    apply_base_style(obj);
    lv_obj_set_style_radius(obj, 8, 0);
    lv_obj_set_style_border_width(obj, 2, 0);
    lv_obj_set_style_pad_all(obj, 8, 0);
    lv_textarea_set_max_length(obj, (int32_t)max_bytes);
    lv_textarea_set_text(obj, text != NULL ? text : "");
    lv_textarea_set_cursor_pos(obj, 0);
    lv_obj_add_event_cb(obj, object_event_cb, LV_EVENT_ALL, NULL);
    sim_widget *w = widget_new(obj, SIM_TEXTAREA, cb, context);
    if (w != NULL) {
        w->text_obj = obj;
    }
    return obj;
}

static void *host_list(void *host, void *parent, mos_rect_t rect, mos_event_cb cb, void *context) {
    (void)host;
    log_call("list");
    lv_obj_t *obj = lv_list_create(widget_base(parent));
    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_obj_set_size(obj, rect.w, rect.h);
    apply_base_style(obj);
    lv_obj_set_style_radius(obj, 8, 0);
    lv_obj_set_style_border_width(obj, 2, 0);
    lv_obj_set_style_border_side(obj, LV_BORDER_SIDE_FULL, 0);
    lv_obj_add_event_cb(obj, object_event_cb, LV_EVENT_ALL, NULL);
    sim_widget *w = widget_new(obj, SIM_LIST, cb, context);
    if (w != NULL) {
        w->text_obj = obj;
    }
    return obj;
}

static int32_t host_list_row_add(void *host, void *list, const char *text) {
    (void)host;
    log_call("list_row_add");
    sim_widget *w = widget_get(list);
    if (w == NULL) {
        return MOS_ERR_INVALID;
    }
    lv_obj_t *row = lv_list_add_button((lv_obj_t *)list, NULL, text != NULL ? text : "");
    lv_obj_set_style_text_font(row, font_for_size(20), 0);
    lv_obj_add_event_cb(row, object_event_cb, LV_EVENT_ALL, NULL);
    sim_widget *rw = widget_new(row, SIM_ROW, w->cb, w->ctx);
    int32_t index = (int32_t)lv_obj_get_index(row);
    if (rw != NULL) {
        rw->index = index;
        rw->text_obj = row;
    }
    return index;
}

static void *host_image(void *host, void *parent, mos_rect_t rect, const mos_bitmap_t *bitmap) {
    (void)host;
    log_call("image");
    if (bitmap == NULL || bitmap->width <= 0 || bitmap->height <= 0) {
        return NULL;
    }
    int32_t stride = sim_bits_stride(bitmap->width);
    uint8_t *bits = (uint8_t *)malloc((size_t)stride * (size_t)bitmap->height);
    if (bits == NULL) {
        return NULL;
    }
    sim_bits view;
    sim_bits_init(&view, bits, bitmap->width, bitmap->height, stride);
    sim_bits_clear(&view, 255);
    sim_bits_blit(&view, bitmap, 0, 0, 128);

    uint8_t *ink = (uint8_t *)malloc((size_t)bitmap->width * (size_t)bitmap->height);
    if (ink == NULL) {
        free(bits);
        return NULL;
    }
    sim_bits_to_a8(&view, ink);
    lv_image_dsc_t *dsc = sim_image_dsc_create_a8(ink, bitmap->width, bitmap->height);
    lv_obj_t *obj = lv_image_create(widget_base(parent));
    lv_image_set_src(obj, dsc);
    lv_obj_set_size(obj, bitmap->width, bitmap->height);
    lv_obj_set_style_image_recolor(obj, lv_color_black(), 0);
    lv_obj_set_style_image_recolor_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_obj_add_event_cb(obj, object_event_cb, LV_EVENT_ALL, NULL);
    sim_widget *w = widget_new(obj, SIM_IMAGE, NULL, NULL);
    if (w != NULL) {
        w->bits = bits;
        w->ink = ink;
        w->dsc = dsc;
        w->w = bitmap->width;
        w->h = bitmap->height;
    } else {
        free(bits);
        free(ink);
        free(dsc);
    }
    return obj;
}

static void *host_canvas(void *host, void *parent, mos_rect_t rect, mos_event_cb cb, void *context) {
    (void)host;
    log_call("canvas");
    if (rect.w <= 0 || rect.h <= 0) {
        return NULL;
    }
    int32_t stride = sim_bits_stride(rect.w);
    uint8_t *bits = (uint8_t *)malloc((size_t)stride * (size_t)rect.h);
    if (bits == NULL) {
        return NULL;
    }
    sim_bits view;
    sim_bits_init(&view, bits, rect.w, rect.h, stride);
    sim_bits_clear(&view, 255);

    uint8_t *ink = (uint8_t *)malloc((size_t)rect.w * (size_t)rect.h);
    if (ink == NULL) {
        free(bits);
        return NULL;
    }
    sim_bits_to_a8(&view, ink);
    lv_image_dsc_t *dsc = sim_image_dsc_create_a8(ink, rect.w, rect.h);
    lv_obj_t *obj = lv_image_create(widget_base(parent));
    lv_image_set_src(obj, dsc);
    lv_obj_set_size(obj, rect.w, rect.h);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_image_recolor(obj, lv_color_black(), 0);
    lv_obj_set_style_image_recolor_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_pos(obj, rect.x, rect.y);
    lv_obj_add_event_cb(obj, object_event_cb, LV_EVENT_ALL, NULL);
    sim_widget *w = widget_new(obj, SIM_CANVAS, cb, context);
    if (w != NULL) {
        w->bits = bits;
        w->ink = ink;
        w->dsc = dsc;
        w->w = rect.w;
        w->h = rect.h;
    } else {
        free(bits);
        free(ink);
        free(dsc);
    }
    return obj;
}

static void host_set_text(void *host, void *widget, const char *text) {
    (void)host;
    log_call("set_text");
    sim_widget *w = widget_get(widget);
    if (w == NULL) {
        return;
    }
    const char *value = text != NULL ? text : "";
    switch (w->kind) {
        case SIM_TEXTAREA:
            lv_textarea_set_text(w->obj, value);
            break;
        case SIM_LABEL:
            lv_label_set_text(w->obj, value);
            break;
        case SIM_BUTTON:
        case SIM_ROW:
            if (w->text_obj != NULL) {
                lv_label_set_text(w->text_obj, value);
            }
            break;
        default:
            break;
    }
}

static const char *host_get_text(void *host, void *widget) {
    (void)host;
    log_call("get_text");
    sim_widget *w = widget_get(widget);
    if (w == NULL) {
        return "";
    }
    switch (w->kind) {
        case SIM_TEXTAREA:
            return lv_textarea_get_text(w->obj);
        case SIM_LABEL:
            return lv_label_get_text(w->obj);
        case SIM_BUTTON:
        case SIM_ROW:
            return w->text_obj != NULL ? lv_label_get_text(w->text_obj) : "";
        default:
            return "";
    }
}

static void host_set_style(void *host, void *widget, const mos_style_t *style) {
    (void)host;
    log_call("set_style");
    if (style == NULL) {
        return;
    }
    sim_widget *w = widget_get(widget);
    if (w == NULL) {
        return;
    }
    lv_obj_t *target = w->text_obj != NULL ? w->text_obj : w->obj;
    if (style->font_size > 0) {
        lv_obj_set_style_text_font(target, font_for_size(style->font_size), 0);
    }
    if (style->radius >= 0) {
        lv_obj_set_style_radius(w->obj, style->radius, 0);
    }
    if (style->border > 0) {
        lv_obj_set_style_border_width(w->obj, style->border, 0);
        lv_obj_set_style_border_color(w->obj, lv_color_black(), 0);
    }
    lv_obj_set_style_bg_color(w->obj, style->filled ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_bg_opa(w->obj, style->filled ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(target, style->filled ? lv_color_white() : lv_color_black(), 0);
    lv_text_align_t align = LV_TEXT_ALIGN_LEFT;
    if (style->align == MOS_ALIGN_CENTER) {
        align = LV_TEXT_ALIGN_CENTER;
    } else if (style->align == MOS_ALIGN_RIGHT) {
        align = LV_TEXT_ALIGN_RIGHT;
    }
    lv_obj_set_style_text_align(target, align, 0);
}

static void host_set_enabled(void *host, void *widget, bool enabled) {
    (void)host;
    log_call("set_enabled");
    if (widget == NULL) {
        return;
    }
    if (enabled) {
        lv_obj_remove_state((lv_obj_t *)widget, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state((lv_obj_t *)widget, LV_STATE_DISABLED);
    }
}

static void host_set_visible(void *host, void *widget, bool visible) {
    (void)host;
    log_call("set_visible");
    if (widget == NULL) {
        return;
    }
    if (visible) {
        lv_obj_remove_flag((lv_obj_t *)widget, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag((lv_obj_t *)widget, LV_OBJ_FLAG_HIDDEN);
    }
}

static void host_set_rect(void *host, void *widget, mos_rect_t rect) {
    (void)host;
    log_call("set_rect");
    if (widget == NULL) {
        return;
    }
    lv_obj_set_pos((lv_obj_t *)widget, rect.x, rect.y);
    lv_obj_set_size((lv_obj_t *)widget, rect.w, rect.h);
}

static void host_clear(void *host, void *widget) {
    (void)host;
    log_call("clear");
    if (widget != NULL) {
        lv_obj_clean((lv_obj_t *)widget);
    }
}

static void host_destroy(void *host, void *widget) {
    (void)host;
    log_call("destroy");
    if (widget != NULL) {
        lv_obj_delete((lv_obj_t *)widget);
    }
}

static void host_invalidate(void *host, void *widget) {
    (void)host;
    log_call("invalidate");
    if (widget != NULL) {
        lv_obj_invalidate((lv_obj_t *)widget);
    }
}

static int32_t host_get_cursor(void *host, void *widget) {
    (void)host;
    log_call("get_cursor");
    sim_widget *w = widget_get(widget);
    if (w == NULL || w->kind != SIM_TEXTAREA) {
        return 0;
    }
    return lv_textarea_get_cursor_pos(w->obj);
}

static void host_set_cursor(void *host, void *widget, int32_t byte_offset) {
    (void)host;
    log_call("set_cursor");
    sim_widget *w = widget_get(widget);
    if (w == NULL || w->kind != SIM_TEXTAREA) {
        return;
    }
    lv_textarea_set_cursor_pos(w->obj, byte_offset);
}

static void host_insert_text(void *host, void *widget, int32_t byte_offset, const char *text) {
    (void)host;
    log_call("insert_text");
    sim_widget *w = widget_get(widget);
    if (w == NULL || w->kind != SIM_TEXTAREA || text == NULL) {
        return;
    }
    int32_t saved = lv_textarea_get_cursor_pos(w->obj);
    (void)saved;
    lv_textarea_set_cursor_pos(w->obj, byte_offset);
    lv_textarea_add_text(w->obj, text);
}

static void host_replace_text(void *host, void *widget, int32_t start, int32_t end, const char *text) {
    (void)host;
    log_call("replace_text");
    sim_widget *w = widget_get(widget);
    if (w == NULL || w->kind != SIM_TEXTAREA) {
        return;
    }
    const char *current = lv_textarea_get_text(w->obj);
    int32_t len = (int32_t)strlen(current);
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (end < start) end = start;
    const char *insert = text != NULL ? text : "";
    int32_t insert_len = (int32_t)strlen(insert);
    size_t cap = (size_t)(len - (end - start) + insert_len) + 1;
    char *buffer = (char *)malloc(cap);
    if (buffer == NULL) {
        return;
    }
    memcpy(buffer, current, (size_t)start);
    memcpy(buffer + start, insert, (size_t)insert_len);
    memcpy(buffer + start + insert_len, current + end, (size_t)(len - end));
    buffer[start + insert_len + (len - end)] = '\0';
    lv_textarea_set_text(w->obj, buffer);
    lv_textarea_set_cursor_pos(w->obj, start + insert_len);
    free(buffer);
}

static void host_focus(void *host, void *widget) {
    (void)host;
    log_call("focus");
    if (widget == NULL) {
        return;
    }
    if (g_focus != NULL && g_focus != (lv_obj_t *)widget) {
        lv_obj_remove_state(g_focus, LV_STATE_FOCUSED);
    }
    g_focus = (lv_obj_t *)widget;
    lv_obj_add_state(g_focus, LV_STATE_FOCUSED);
}

static void host_show_keyboard(void *host, void *widget, bool show) {
    (void)host;
    log_call("show_keyboard");
    /* The real shell owns the on-screen keyboard; the simulator records the
     * request only, typing arrives through the script instead. */
    (void)widget;
    (void)show;
}

/* ------------------------------------------------------------------ dialogs */

static void toast_timer_cb(lv_timer_t *timer) {
    lv_obj_t *obj = (lv_obj_t *)lv_timer_get_user_data(timer);
    if (obj != NULL) {
        lv_obj_delete(obj);
    }
    lv_timer_delete(timer);
}

static void host_toast(void *host, const char *text) {
    (void)host;
    log_call("toast");
    if (text == NULL) {
        return;
    }
    if (g_toast != NULL) {
        lv_obj_delete(g_toast);
        g_toast = NULL;
    }
    lv_obj_t *box = lv_obj_create((lv_obj_t *)g_root);
    lv_obj_remove_style_all(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(box, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 12, 0);
    lv_obj_set_style_pad_hor(box, 16, 0);
    lv_obj_set_style_pad_ver(box, 10, 0);
    lv_obj_t *label = lv_label_create(box);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_text_font(label, font_for_size(18), 0);
    lv_obj_update_layout(label);
    lv_obj_set_size(box, lv_obj_get_self_width(label) + 32, lv_obj_get_self_height(label) + 20);
    lv_obj_center(label);
    lv_obj_align(box, LV_ALIGN_BOTTOM_MID, 0, -32);
    lv_obj_add_event_cb(box, object_event_cb, LV_EVENT_ALL, NULL);
    sim_widget *w = widget_new(box, SIM_TOAST, NULL, NULL);
    if (w != NULL) {
        w->text_obj = label;
    }
    g_toast = box;
    lv_timer_create(toast_timer_cb, 4000, box);
}

static void dialog_ok_cb(lv_event_t *e) {
    lv_obj_t *dialog = (lv_obj_t *)lv_event_get_user_data(e);
    sim_widget *w = widget_get(dialog);
    static int result = 1;
    result = 1;
    if (w != NULL && w->cb != NULL) {
        w->cb((void *)dialog, MOS_EVENT_SUBMIT, &result, w->ctx);
    }
    lv_obj_delete(dialog);
}

static void dialog_cancel_cb(lv_event_t *e) {
    lv_obj_t *dialog = (lv_obj_t *)lv_event_get_user_data(e);
    sim_widget *w = widget_get(dialog);
    static int result = 0;
    result = 0;
    if (w != NULL && w->cb != NULL) {
        w->cb((void *)dialog, MOS_EVENT_SUBMIT, &result, w->ctx);
    }
    lv_obj_delete(dialog);
}

static void show_dialog(bool confirm, const char *title, const char *text, mos_event_cb cb, void *context) {
    if (g_dialog != NULL) {
        lv_obj_delete(g_dialog);
        g_dialog = NULL;
    }
    lv_obj_t *overlay = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(overlay);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(overlay, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_set_size(overlay, lv_pct(100), lv_pct(100));
    lv_obj_set_pos(overlay, 0, 0);

    lv_obj_t *box = lv_obj_create(overlay);
    lv_obj_set_size(box, 520, confirm ? 260 : 240);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, lv_color_white(), 0);
    lv_obj_set_style_border_color(box, lv_color_black(), 0);
    lv_obj_set_style_border_width(box, 2, 0);
    lv_obj_set_style_radius(box, 16, 0);
    lv_obj_set_style_pad_all(box, 20, 0);

    lv_obj_t *title_label = lv_label_create(box);
    lv_label_set_text(title_label, title != NULL ? title : "");
    lv_obj_set_style_text_font(title_label, font_for_size(24), 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *body = lv_label_create(box);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(body, 460);
    lv_label_set_text(body, text != NULL ? text : "");
    lv_obj_set_style_text_font(body, font_for_size(18), 0);
    lv_obj_align(body, LV_ALIGN_TOP_LEFT, 0, 44);

    lv_obj_t *ok = lv_button_create(box);
    lv_obj_set_size(ok, 140, 44);
    lv_obj_align(ok, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_border_width(ok, 2, 0);
    lv_obj_set_style_border_color(ok, lv_color_black(), 0);
    lv_obj_set_style_bg_color(ok, lv_color_white(), 0);
    lv_obj_t *ok_label = lv_label_create(ok);
    lv_label_set_text(ok_label, "OK");
    lv_obj_center(ok_label);
    lv_obj_add_event_cb(ok, dialog_ok_cb, LV_EVENT_CLICKED, overlay);

    if (confirm) {
        lv_obj_t *cancel = lv_button_create(box);
        lv_obj_set_size(cancel, 140, 44);
        lv_obj_align(cancel, LV_ALIGN_BOTTOM_LEFT, 0, 0);
        lv_obj_set_style_border_width(cancel, 2, 0);
        lv_obj_set_style_border_color(cancel, lv_color_black(), 0);
        lv_obj_set_style_bg_color(cancel, lv_color_white(), 0);
        lv_obj_t *cancel_label = lv_label_create(cancel);
        lv_label_set_text(cancel_label, "Cancel");
        lv_obj_center(cancel_label);
        lv_obj_add_event_cb(cancel, dialog_cancel_cb, LV_EVENT_CLICKED, overlay);
    }

    lv_obj_add_event_cb(overlay, object_event_cb, LV_EVENT_ALL, NULL);
    sim_widget *w = widget_new(overlay, SIM_DIALOG, cb, context);
    if (w != NULL) {
        w->text_obj = body;
    }
    g_dialog = overlay;
}

static void host_dialog_message(void *host, const char *title, const char *text, mos_event_cb cb, void *context) {
    (void)host;
    log_call("dialog_message");
    show_dialog(false, title, text, cb, context);
}

static void host_dialog_confirm(void *host, const char *title, const char *text, mos_event_cb cb, void *context) {
    (void)host;
    log_call("dialog_confirm");
    show_dialog(true, title, text, cb, context);
}

/* ------------------------------------------------------------------ text */

static const void *host_font_load(void *host, const char *name, int32_t size) {
    (void)host;
    (void)name;
    log_call("font_load");
    return (const void *)font_for_size(size);
}

static void host_font_free(void *host, const void *font) {
    (void)host;
    (void)font;
    log_call("font_free");
}

static void host_text_measure(void *host, const void *font, const char *text, int32_t max_width, int32_t *w,
                              int32_t *h) {
    (void)host;
    log_call("text_measure");
    lv_point_t size = {0, 0};
    const lv_font_t *f = font != NULL ? (const lv_font_t *)font : font_for_size(20);
    lv_text_get_size(&size, text != NULL ? text : "", f, 0, 0, max_width > 0 ? max_width : LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    if (w != NULL) {
        *w = size.x;
    }
    if (h != NULL) {
        *h = size.y;
    }
}

static int32_t host_text_wrap(void *host, const void *font, const char *text, int32_t width, int32_t *line_offsets,
                              int32_t max_lines) {
    (void)host;
    log_call("text_wrap");
    if (text == NULL || max_lines <= 0) {
        return 0;
    }
    const lv_font_t *f = font != NULL ? (const lv_font_t *)font : font_for_size(20);
    int32_t lines = 0;
    int32_t len = (int32_t)strlen(text);
    int32_t line_start = 0;
    int32_t last_break = -1;
    int32_t i = 0;
    while (i <= len && lines < max_lines) {
        int32_t measure_end = i;
        lv_point_t size;
        char scratch[512];
        int32_t chunk = measure_end - line_start;
        if (chunk > (int32_t)sizeof(scratch) - 1) {
            chunk = (int32_t)sizeof(scratch) - 1;
        }
        memcpy(scratch, text + line_start, (size_t)chunk);
        scratch[chunk] = '\0';
        lv_text_get_size(&size, scratch, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);

        bool at_end = (i == len);
        bool overflow = size.x > width;
        if (at_end || overflow) {
            int32_t break_at = (overflow && last_break > line_start) ? last_break : i;
            if (line_offsets != NULL) {
                line_offsets[lines] = line_start;
            }
            ++lines;
            line_start = break_at;
            if (break_at < len && text[break_at] == ' ') {
                ++line_start;
            }
            last_break = -1;
            i = line_start;
            if (line_start >= len) {
                break;
            }
            continue;
        }
        if (text[i] == ' ' || text[i] == '\n') {
            last_break = text[i] == '\n' ? i : i;
            if (text[i] == '\n') {
                if (line_offsets != NULL) {
                    line_offsets[lines] = line_start;
                }
                ++lines;
                line_start = i + 1;
                last_break = -1;
                i = line_start;
                if (line_start >= len || lines >= max_lines) {
                    break;
                }
                continue;
            }
        }
        ++i;
    }
    return lines;
}

/* ------------------------------------------------------------------ canvas */

static sim_bits canvas_view(void *canvas, sim_widget **out) {
    sim_bits view = {NULL, 0, 0, 0};
    sim_widget *w = widget_get(canvas);
    if (w == NULL || (w->kind != SIM_CANVAS && w->kind != SIM_IMAGE) || w->bits == NULL) {
        return view;
    }
    sim_bits_init(&view, w->bits, w->w, w->h, sim_bits_stride(w->w));
    if (out != NULL) {
        *out = w;
    }
    return view;
}

static void host_canvas_clear(void *host, void *canvas, uint8_t level) {
    (void)host;
    log_call("canvas_clear");
    sim_widget *w = NULL;
    sim_bits view = canvas_view(canvas, &w);
    if (view.bits != NULL) {
        sim_bits_clear(&view, level);
    }
}

static void host_canvas_pixel(void *host, void *canvas, int32_t x, int32_t y, uint8_t level) {
    (void)host;
    log_call("canvas_pixel");
    sim_widget *w = NULL;
    sim_bits view = canvas_view(canvas, &w);
    if (view.bits != NULL) {
        sim_bits_pixel(&view, x, y, level);
    }
}

static void host_canvas_line(void *host, void *canvas, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                             uint8_t level) {
    (void)host;
    log_call("canvas_line");
    sim_widget *w = NULL;
    sim_bits view = canvas_view(canvas, &w);
    if (view.bits != NULL) {
        sim_bits_line(&view, x0, y0, x1, y1, 1, level);
    }
}

static void host_canvas_rect(void *host, void *canvas, mos_rect_t rect, uint8_t level, int32_t thickness,
                             bool fill) {
    (void)host;
    log_call("canvas_rect");
    sim_widget *w = NULL;
    sim_bits view = canvas_view(canvas, &w);
    if (view.bits != NULL) {
        sim_bits_rect(&view, rect, level, thickness, fill);
    }
}

static void host_canvas_text(void *host, void *canvas, const void *font, int32_t x, int32_t y, const char *text,
                             uint8_t level) {
    (void)host;
    log_call("canvas_text");
    sim_widget *w = NULL;
    sim_bits view = canvas_view(canvas, &w);
    if (view.bits != NULL) {
        sim_bits_text(&view, font != NULL ? (const lv_font_t *)font : font_for_size(20), x, y,
                      text != NULL ? text : "", level);
    }
}

static void host_canvas_blit(void *host, void *canvas, const mos_bitmap_t *bitmap, int32_t x, int32_t y,
                             uint8_t threshold) {
    (void)host;
    log_call("canvas_blit");
    sim_widget *w = NULL;
    sim_bits view = canvas_view(canvas, &w);
    if (view.bits != NULL) {
        sim_bits_blit(&view, bitmap, x, y, threshold);
    }
}

static void host_canvas_commit(void *host, void *canvas) {
    (void)host;
    log_call("canvas_commit");
    sim_widget *w = widget_get(canvas);
    if (w != NULL && w->ink != NULL) {
        sim_bits view;
        sim_bits_init(&view, w->bits, w->w, w->h, sim_bits_stride(w->w));
        sim_bits_to_a8(&view, w->ink);
        lv_obj_invalidate(w->obj);
    }
}

/* ------------------------------------------------------------------ storage */

static void *host_file_open(void *host, const char *path, uint32_t flags) {
    (void)host;
    log_call("file_open");
    char full[600];
    if (!safe_rel(path) || !join_path(g_app_dir, path, full, sizeof(full))) {
        return NULL;
    }
    bool read = (flags & MOS_FILE_READ) != 0;
    bool write = (flags & MOS_FILE_WRITE) != 0;
    bool create = (flags & MOS_FILE_CREATE) != 0;
    bool truncate = (flags & MOS_FILE_TRUNCATE) != 0;
    bool append = (flags & MOS_FILE_APPEND) != 0;

    bool exclusive = (flags & MOS_FILE_EXCLUSIVE) != 0;
    if (exclusive && flags != (MOS_FILE_WRITE | MOS_FILE_CREATE | MOS_FILE_EXCLUSIVE)) return NULL;
    const char *mode;
    if (exclusive) {
        mode = "wbx";
    } else if (read && !write) {
        mode = "rb";
    } else if (truncate || (create && !read)) {
        mode = "wb";
    } else if (append) {
        mode = "ab";
    } else {
        mode = "r+b";
    }
    FILE *handle = fopen(full, mode);
    if (handle == NULL && create && !read && !exclusive) {
        handle = fopen(full, "wb");
    }
    if (handle == NULL) {
        return NULL;
    }
    sim_file *file = (sim_file *)calloc(1, sizeof(*file));
    if (file == NULL) {
        fclose(handle);
        return NULL;
    }
    file->handle = handle;
    return file;
}

static int32_t host_file_read(void *host, void *file_handle, void *buffer, uint32_t bytes) {
    (void)host;
    log_call("file_read");
    sim_file *file = (sim_file *)file_handle;
    if (file == NULL || buffer == NULL) {
        return MOS_ERR_INVALID;
    }
    size_t read = fread(buffer, 1, bytes, file->handle);
    return (int32_t)read;
}

static int32_t host_file_write(void *host, void *file_handle, const void *buffer, uint32_t bytes) {
    (void)host;
    log_call("file_write");
    sim_file *file = (sim_file *)file_handle;
    if (file == NULL || buffer == NULL) {
        return MOS_ERR_INVALID;
    }
    size_t written = fwrite(buffer, 1, bytes, file->handle);
    return (int32_t)written;
}

static int32_t host_file_seek(void *host, void *file_handle, int64_t offset, int whence) {
    (void)host;
    log_call("file_seek");
    sim_file *file = (sim_file *)file_handle;
    if (file == NULL) {
        return MOS_ERR_INVALID;
    }
    int origin = SEEK_SET;
    if (whence == 1) {
        origin = SEEK_CUR;
    } else if (whence == 2) {
        origin = SEEK_END;
    }
    return fseek(file->handle, (long)offset, origin) == 0 ? MOS_OK : MOS_ERR_IO;
}

static int64_t host_file_size(void *host, void *file_handle) {
    (void)host;
    log_call("file_size");
    sim_file *file = (sim_file *)file_handle;
    if (file == NULL) {
        return MOS_ERR_INVALID;
    }
    long here = ftell(file->handle);
    if (fseek(file->handle, 0, SEEK_END) != 0) {
        return MOS_ERR_IO;
    }
    long size = ftell(file->handle);
    fseek(file->handle, here, SEEK_SET);
    return (int64_t)size;
}

static void host_file_close(void *host, void *file_handle) {
    (void)host;
    log_call("file_close");
    sim_file *file = (sim_file *)file_handle;
    if (file != NULL) {
        fclose(file->handle);
        free(file);
    }
}

static mos_result_t host_file_truncate(void *host, const char *path, int64_t size) {
    (void)host;
    log_call("file_truncate");
    char full[600];
    if (!safe_rel(path) || !join_path(g_app_dir, path, full, sizeof(full))) {
        return MOS_ERR_INVALID;
    }
    return truncate(full, (off_t)size) == 0 ? MOS_OK : MOS_ERR_IO;
}

static mos_result_t host_file_remove(void *host, const char *path) {
    (void)host;
    log_call("file_remove");
    char full[600];
    if (!safe_rel(path) || !join_path(g_app_dir, path, full, sizeof(full))) {
        return MOS_ERR_INVALID;
    }
    return remove(full) == 0 ? MOS_OK : MOS_ERR_IO;
}

static bool sim_backup_path(const char *target, char *out, size_t cap) {
    const char *slash = strrchr(target, '/');
    if (slash == NULL || slash == target) {
        return false;
    }
    const char *base = slash + 1;
    int n = snprintf(out, cap, "%.*s/.mosrep.%s.backup", (int)(slash - target), target, base);
    return n > 0 && (size_t)n < cap;
}

/* Host simulator parity for P1-08: never delete/overwrite the live target in
 * one POSIX rename; move the old target to an owned sibling backup, publish
 * the source onto the now-absent destination, and restore on failure. */
static mos_result_t host_file_rename_safe(const char *source, const char *destination) {
    struct stat sst, dst;
    if (strcmp(source, destination) == 0) {
        return lstat(source, &sst) == 0 ? MOS_OK : MOS_ERR_IO;
    }
    bool d_exists = lstat(destination, &dst) == 0;
    if (!d_exists) {
        if (errno != ENOENT) {
            return MOS_ERR_IO;
        }
        return rename(source, destination) == 0 ? MOS_OK : MOS_ERR_IO;
    }
    if (lstat(source, &sst) != 0) {
        return MOS_ERR_IO;
    }
    if (!S_ISREG(sst.st_mode) || !S_ISREG(dst.st_mode)) {
        return MOS_ERR_UNSUPPORTED;
    }
    char backup[700];
    if (!sim_backup_path(destination, backup, sizeof(backup))) {
        return MOS_ERR_IO;
    }
    struct stat bst;
    if (lstat(backup, &bst) == 0) {
        return MOS_ERR_IO; /* reserved-name collision: leave foreign file */
    }
    if (rename(destination, backup) != 0) {
        return MOS_ERR_IO;
    }
    if (rename(source, destination) != 0) {
        if (rename(backup, destination) != 0) {
            return MOS_ERR_IO; /* backup retained for manual/next-run recovery */
        }
        return MOS_ERR_IO;
    }
    (void)unlink(backup);
    return MOS_OK;
}

static mos_result_t host_file_rename(void *host, const char *from, const char *to) {
    (void)host;
    log_call("file_rename");
    char a[600], b[600];
    if (!safe_rel(from) || !safe_rel(to) || !join_path(g_app_dir, from, a, sizeof(a)) ||
        !join_path(g_app_dir, to, b, sizeof(b))) {
        return MOS_ERR_INVALID;
    }
    return host_file_rename_safe(a, b);
}

static int32_t host_dir_list(void *host, const char *path, void *out, uint32_t max_bytes) {
    (void)host;
    log_call("dir_list");
    char full[600];
    const char *rel = (path == NULL || path[0] == '\0') ? "." : path;
    if (!join_path(g_app_dir, rel, full, sizeof(full))) {
        return MOS_ERR_INVALID;
    }
    DIR *dir = opendir(full);
    if (dir == NULL) {
        return MOS_ERR_IO;
    }
    char *buffer = (char *)malloc(8192);
    if (buffer == NULL) {
        closedir(dir);
        return MOS_ERR_NOMEM;
    }
    size_t at = 0;
    at += (size_t)snprintf(buffer + at, 8192 - at, "[");
    struct dirent *entry;
    bool first = true;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        char child[900];
        struct stat st;
        if (snprintf(child, sizeof(child), "%s/%s", full, entry->d_name) >= (int)sizeof(child)) {
            continue;
        }
        bool is_dir = stat(child, &st) == 0 && S_ISDIR(st.st_mode);
        long long size = is_dir ? 0 : (stat(child, &st) == 0 ? (long long)st.st_size : 0);
        int n = snprintf(buffer + at, 8192 - at, "%s{\"name\":\"%s\",\"size\":%lld,\"dir\":%s}", first ? "" : ",",
                         entry->d_name, size, is_dir ? "true" : "false");
        if (n < 0 || at + (size_t)n >= 8192 - 2) {
            break;
        }
        at += (size_t)n;
        first = false;
    }
    closedir(dir);
    at += (size_t)snprintf(buffer + at, 8192 - at, "]");
    int32_t result = (int32_t)at;
    if (out != NULL) {
        uint32_t copy = (uint32_t)at + 1 <= max_bytes ? (uint32_t)at + 1 : max_bytes;
        memcpy(out, buffer, copy > at ? at : copy);
        if (copy > at) {
            ((char *)out)[at] = '\0';
        }
        result = (int32_t)(copy > at ? at : copy);
    }
    free(buffer);
    return result;
}

static mos_result_t host_shared_read(void *host, const char *path, void *buffer, uint32_t bytes, uint32_t *read) {
    (void)host;
    log_call("shared_read");
    if (read != NULL) {
        *read = 0;
    }
    char full[600];
    if (!safe_rel(path) || !join_path(g_shared_dir, path, full, sizeof(full))) {
        return MOS_ERR_INVALID;
    }
    FILE *f = fopen(full, "rb");
    if (f == NULL) {
        return MOS_ERR_IO;
    }
    size_t got = fread(buffer, 1, bytes, f);
    fclose(f);
    if (read != NULL) {
        *read = (uint32_t)got;
    }
    return MOS_OK;
}

/* ------------------------------------------------------------------ system */

static int64_t host_time_epoch(void *host) {
    (void)host;
    log_call("time_epoch");
    return g_time_base + (now_ms() - g_start_ms) / 1000 + g_sleep_ms / 1000;
}

static int32_t host_battery_percent(void *host) {
    (void)host;
    log_call("battery_percent");
    return 86;
}

static void host_notify(void *host, const char *title, const char *text) {
    (void)host;
    log_call("notify");
    printf("  notify: %s / %s\n", title != NULL ? title : "", text != NULL ? text : "");
}

static void host_vibrate(void *host, uint32_t ms) {
    (void)host;
    log_call("vibrate");
    printf("  vibrate: %u ms\n", ms);
}

static void host_keep_awake(void *host, bool on) {
    (void)host;
    log_call("keep_awake");
    printf("  keep_awake: %s\n", on ? "on" : "off");
}

static void host_exit(void *host, int32_t code) {
    (void)host;
    log_call("exit");
    g_exit = true;
    printf("  exit(%d)\n", (int)code);
}

static bool read_text_file(const char *path, char *buffer, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        buffer[0] = '\0';
        return false;
    }
    size_t got = fread(buffer, 1, cap - 1, f);
    fclose(f);
    buffer[got] = '\0';
    return true;
}

static bool host_setting_get(void *host, const char *key, char *out, uint32_t max_bytes) {
    (void)host;
    log_call("setting_get");
    if (key == NULL || out == NULL || max_bytes == 0) {
        return false;
    }
    char content[8192];
    read_text_file(g_settings_path, content, sizeof(content));
    size_t key_len = strlen(key);
    const char *line = content;
    while (*line != '\0') {
        const char *end = strchr(line, '\n');
        size_t line_len = end != NULL ? (size_t)(end - line) : strlen(line);
        if (line_len > key_len && strncmp(line, key, key_len) == 0 && line[key_len] == '=') {
            size_t value_len = line_len - key_len - 1;
            if (value_len >= max_bytes) {
                value_len = max_bytes - 1;
            }
            memcpy(out, line + key_len + 1, value_len);
            out[value_len] = '\0';
            return true;
        }
        line = end != NULL ? end + 1 : line + line_len;
    }
    return false;
}

static int32_t sim_timezone_offset(void) {
    char content[8192];
    if (!read_text_file(g_settings_path, content, sizeof(content))) {
        return 0;
    }
    const char *key = "locale.tz_offset_min";
    const size_t key_len = strlen(key);
    const char *line = content;
    while (*line != '\0') {
        const char *end = strchr(line, '\n');
        size_t line_len = end != NULL ? (size_t)(end - line) : strlen(line);
        if (line_len > key_len && strncmp(line, key, key_len) == 0 && line[key_len] == '=') {
            char value[32];
            size_t value_len = line_len - key_len - 1;
            if (value_len >= sizeof(value)) value_len = sizeof(value) - 1;
            memcpy(value, line + key_len + 1, value_len);
            value[value_len] = '\0';
            return mos_time_math_parse_offset(value);
        }
        line = end != NULL ? end + 1 : line + line_len;
    }
    return 0;
}

static mos_result_t host_local_time_snapshot(void *host, mos_local_time_snapshot_t *out,
                                             uint32_t out_size) {
    (void)host;
    log_call("local_time_snapshot");
    const int64_t utc = g_time_base + (now_ms() - g_start_ms) / 1000 + g_sleep_ms / 1000;
    return mos_time_math_build_snapshot(utc, sim_timezone_offset(), out, out_size);
}

static bool host_setting_set(void *host, const char *key, const char *value) {
    (void)host;
    log_call("setting_set");
    if (key == NULL || value == NULL) {
        return false;
    }
    char content[8192];
    read_text_file(g_settings_path, content, sizeof(content));
    char next[8192];
    size_t at = 0;
    size_t key_len = strlen(key);
    const char *line = content;
    bool replaced = false;
    while (*line != '\0') {
        const char *end = strchr(line, '\n');
        size_t line_len = end != NULL ? (size_t)(end - line) : strlen(line);
        if (line_len > key_len && strncmp(line, key, key_len) == 0 && line[key_len] == '=') {
            at += (size_t)snprintf(next + at, sizeof(next) - at, "%s=%s\n", key, value);
            replaced = true;
        } else if (line_len > 0) {
            at += (size_t)snprintf(next + at, sizeof(next) - at, "%.*s\n", (int)line_len, line);
        }
        line = end != NULL ? end + 1 : line + line_len;
    }
    if (!replaced) {
        at += (size_t)snprintf(next + at, sizeof(next) - at, "%s=%s\n", key, value);
    }
    FILE *f = fopen(g_settings_path, "wb");
    if (f == NULL) {
        return false;
    }
    size_t written = fwrite(next, 1, at, f);
    fclose(f);
    return written == at;
}

/* ------------------------------------------------------------------ tasks */

static void *task_trampoline(void *arg) {
    sim_task *task = (sim_task *)arg;
    task->fn(task->arg);
    return NULL;
}

static void *host_task_spawn(void *host, void (*fn)(void *), void *arg, const char *name, uint32_t stack_bytes,
                             int32_t priority) {
    (void)host;
    (void)name;
    (void)stack_bytes;
    (void)priority;
    log_call("task_spawn");
    if (fn == NULL) {
        return NULL;
    }
    sim_task *task = (sim_task *)calloc(1, sizeof(*task));
    if (task == NULL) {
        return NULL;
    }
    task->fn = fn;
    task->arg = arg;
    if (pthread_create(&task->thread, NULL, task_trampoline, task) != 0) {
        free(task);
        return NULL;
    }
    return task;
}

static void host_task_join(void *host, void *handle) {
    (void)host;
    log_call("task_join");
    sim_task *task = (sim_task *)handle;
    if (task != NULL) {
        pthread_join(task->thread, NULL);
        free(task);
    }
}

static void *host_mutex_create(void *host) {
    (void)host;
    log_call("mutex_create");
    pthread_mutex_t *mutex = (pthread_mutex_t *)calloc(1, sizeof(*mutex));
    if (mutex == NULL) {
        return NULL;
    }
    pthread_mutex_init(mutex, NULL);
    return mutex;
}

static bool host_mutex_lock(void *host, void *handle, uint32_t timeout_ms) {
    (void)host;
    log_call("mutex_lock");
    pthread_mutex_t *mutex = (pthread_mutex_t *)handle;
    if (mutex == NULL) {
        return false;
    }
    if (timeout_ms == 0) {
        return pthread_mutex_trylock(mutex) == 0;
    }
    return pthread_mutex_lock(mutex) == 0;
}

static void host_mutex_unlock(void *host, void *handle) {
    (void)host;
    log_call("mutex_unlock");
    pthread_mutex_t *mutex = (pthread_mutex_t *)handle;
    if (mutex != NULL) {
        pthread_mutex_unlock(mutex);
    }
}

static void host_sleep_ms(void *host, uint32_t ms) {
    (void)host;
    log_call("sleep_ms");
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
    g_sleep_ms += (int64_t)ms;
}

/* ------------------------------------------------------------------ network */

static int32_t host_http_request(void *host, const char *method, const char *url, const char *headers,
                                 const uint8_t *body, uint32_t body_len,
                                 void (*on_chunk)(void *ctx, const uint8_t *data, uint32_t len), void *ctx) {
    (void)host;
    (void)method;
    (void)url;
    (void)headers;
    (void)body;
    (void)body_len;
    (void)on_chunk;
    (void)ctx;
    log_call("http_request");
    /* The simulator has no network by design: the device capability is off. */
    return MOS_ERR_UNSUPPORTED;
}

static int32_t host_http_request_ex(void *host, const char *method, const char *url, const char *headers,
                                    const uint8_t *body, uint32_t body_len, uint32_t timeout_ms,
                                    int32_t *status_out,
                                    void (*on_chunk)(void *ctx, const uint8_t *data, uint32_t len),
                                    void *ctx) {
    (void)host;
    (void)method;
    (void)url;
    (void)headers;
    (void)body;
    (void)body_len;
    (void)timeout_ms;
    (void)on_chunk;
    (void)ctx;
    log_call("http_request_ex");
    if (status_out != NULL) {
        *status_out = 0;
    }
    return MOS_ERR_UNSUPPORTED;
}

/* ------------------------------------------------------- ABI 2.1 additions */

static uint32_t g_refresh_mode;

static void host_display_refresh(void *host, uint32_t mode) {
    (void)host;
    log_call("display_refresh");
    g_refresh_mode = mode;
    /* The host renders whole frames, so every mode ends up as a repaint. The
     * requested mode is recorded for scripts and diagnostics. */
    printf("  display_refresh: %s\n", mode == MOS_REFRESH_FULL     ? "full"
                                       : mode == MOS_REFRESH_PARTIAL ? "partial"
                                       : mode == MOS_REFRESH_FAST    ? "fast"
                                       : mode == MOS_REFRESH_CLEAN   ? "clean"
                                                                     : "unknown");
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(NULL);
}

static int32_t host_dir_create(void *host, const char *path) {
    (void)host;
    log_call("dir_create");
    char full[600];
    if (!safe_rel(path) || !join_path(g_app_dir, path, full, sizeof(full))) {
        return MOS_ERR_INVALID;
    }
    /* make_dirs() accepts existing directories, so creating twice is fine. */
    return make_dirs(full) ? MOS_OK : MOS_ERR_IO;
}

static int32_t host_shared_read_at(void *host, const char *path, int64_t offset, void *buffer, uint32_t bytes,
                                   uint32_t *read_out) {
    (void)host;
    log_call("shared_read_at");
    if (read_out != NULL) {
        *read_out = 0;
    }
    char full[600];
    if (!safe_rel(path) || !join_path(g_shared_dir, path, full, sizeof(full))) {
        return MOS_ERR_INVALID;
    }
    FILE *f = fopen(full, "rb");
    if (f == NULL) {
        return MOS_ERR_IO;
    }
    if (offset < 0 || fseek(f, (long)offset, SEEK_SET) != 0) {
        fclose(f);
        return MOS_ERR_IO;
    }
    size_t got = fread(buffer, 1, bytes, f);
    fclose(f);
    if (read_out != NULL) {
        *read_out = (uint32_t)got;
    }
    return MOS_OK;
}

/* Secrets live outside the app's data folder so file_* cannot enumerate them. */
static char g_secret_path[512];

static bool secret_key_ok(const char *key) {
    if (key == NULL || key[0] == '\0' || strlen(key) > 64) {
        return false;
    }
    return strchr(key, '=') == NULL && strchr(key, '\n') == NULL;
}

static bool secret_get_raw(const char *key, char *out, uint32_t max_bytes) {
    char content[8192];
    read_text_file(g_secret_path, content, sizeof(content));
    size_t key_len = strlen(key);
    const char *line = content;
    while (*line != '\0') {
        const char *end = strchr(line, '\n');
        size_t line_len = end != NULL ? (size_t)(end - line) : strlen(line);
        if (line_len > key_len && strncmp(line, key, key_len) == 0 && line[key_len] == '=') {
            size_t value_len = line_len - key_len - 1;
            if (value_len >= max_bytes) {
                value_len = max_bytes - 1;
            }
            if (out != NULL) {
                memcpy(out, line + key_len + 1, value_len);
                out[value_len] = '\0';
            }
            return true;
        }
        line = end != NULL ? end + 1 : line + line_len;
    }
    return false;
}

static bool secret_store(const char *key, const char *value, bool remove_only) {
    char content[8192];
    read_text_file(g_secret_path, content, sizeof(content));
    char next[8192];
    size_t at = 0;
    size_t key_len = strlen(key);
    const char *line = content;
    bool replaced = false;
    while (*line != '\0') {
        const char *end = strchr(line, '\n');
        size_t line_len = end != NULL ? (size_t)(end - line) : strlen(line);
        if (line_len > key_len && strncmp(line, key, key_len) == 0 && line[key_len] == '=') {
            if (!remove_only && value != NULL) {
                at += (size_t)snprintf(next + at, sizeof(next) - at, "%s=%s\n", key, value);
            }
            replaced = true;
        } else if (line_len > 0) {
            at += (size_t)snprintf(next + at, sizeof(next) - at, "%.*s\n", (int)line_len, line);
        }
        line = end != NULL ? end + 1 : line + line_len;
    }
    if (!replaced && !remove_only && value != NULL) {
        at += (size_t)snprintf(next + at, sizeof(next) - at, "%s=%s\n", key, value);
    }
    FILE *f = fopen(g_secret_path, "wb");
    if (f == NULL) {
        return false;
    }
    size_t written = fwrite(next, 1, at, f);
    fclose(f);
    return written == at;
}

static bool host_secret_set(void *host, const char *key, const char *value) {
    (void)host;
    log_call("secret_set");
    if (!secret_key_ok(key) || value == NULL || strchr(value, '\n') != NULL) {
        return false;
    }
    return secret_store(key, value, false);
}

static bool host_secret_get(void *host, const char *key, char *out, uint32_t max_bytes) {
    (void)host;
    log_call("secret_get");
    if (!secret_key_ok(key) || out == NULL || max_bytes == 0) {
        return false;
    }
    return secret_get_raw(key, out, max_bytes);
}

static bool host_secret_remove(void *host, const char *key) {
    (void)host;
    log_call("secret_remove");
    if (!secret_key_ok(key)) {
        return false;
    }
    return secret_store(key, NULL, true);
}

/* One font family on the host: Montserrat at the sizes lv_conf.h enables. */
static const char *const k_font_families[] = {"Montserrat"};
#define FONT_FAMILY_COUNT ((int32_t)(sizeof(k_font_families) / sizeof(k_font_families[0])))

static int32_t host_font_count(void *host) {
    (void)host;
    log_call("font_count");
    return FONT_FAMILY_COUNT;
}

static const char *host_font_name(void *host, int32_t index) {
    (void)host;
    log_call("font_name");
    if (index < 0 || index >= FONT_FAMILY_COUNT) {
        return NULL;
    }
    return k_font_families[index];
}

static bool host_font_available(void *host, const char *name) {
    (void)host;
    log_call("font_available");
    if (name == NULL) {
        return false;
    }
    for (int32_t i = 0; i < FONT_FAMILY_COUNT; ++i) {
        const char *a = k_font_families[i];
        const char *b = name;
        while (*a != '\0' && *b != '\0') {
            char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
            char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
            if (ca != cb) {
                break;
            }
            ++a;
            ++b;
        }
        if (*a == '\0' && *b == '\0') {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ input */

static void pointer_read_cb(lv_indev_t *indev, lv_indev_data_t *data) {
    (void)indev;
    data->point.x = g_pointer_pos.x;
    data->point.y = g_pointer_pos.y;
    data->state = g_pointer_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

void sim_input_tap(int32_t x, int32_t y) {
    g_pointer_pos.x = x;
    g_pointer_pos.y = y;
    g_pointer_down = true;
    if (g_pointer != NULL) {
        lv_indev_read(g_pointer);
    }
    g_pointer_down = false;
    if (g_pointer != NULL) {
        lv_indev_read(g_pointer);
    }
    lv_refr_now(NULL);
}

void sim_input_text(const char *utf8) {
    if (utf8 == NULL) {
        return;
    }
    sim_widget *w = widget_get(g_focus);
    if (w == NULL || w->kind != SIM_TEXTAREA) {
        return;
    }
    lv_textarea_add_text(w->obj, utf8);
    lv_refr_now(NULL);
}

void sim_input_key(mos_key_t key, const char *text) {
    sim_widget *w = widget_get(g_focus);
    mos_key_event_t event;
    event.key = key;
    event.mods = 0;
    event.text = text;

    if (w != NULL && w->kind == SIM_TEXTAREA) {
        switch (key) {
            case MOS_KEY_BACKSPACE:
                lv_textarea_delete_char(w->obj);
                lv_refr_now(NULL);
                return;
            case MOS_KEY_DELETE:
                lv_textarea_delete_char_forward(w->obj);
                lv_refr_now(NULL);
                return;
            case MOS_KEY_LEFT:
                lv_textarea_cursor_left(w->obj);
                lv_refr_now(NULL);
                return;
            case MOS_KEY_RIGHT:
                lv_textarea_cursor_right(w->obj);
                lv_refr_now(NULL);
                return;
            case MOS_KEY_UP:
                lv_textarea_cursor_up(w->obj);
                lv_refr_now(NULL);
                return;
            case MOS_KEY_DOWN:
                lv_textarea_cursor_down(w->obj);
                lv_refr_now(NULL);
                return;
            case MOS_KEY_HOME:
                lv_textarea_set_cursor_pos(w->obj, 0);
                lv_refr_now(NULL);
                return;
            case MOS_KEY_END: {
                const char *value = lv_textarea_get_text(w->obj);
                lv_textarea_set_cursor_pos(w->obj, (int32_t)strlen(value));
                lv_refr_now(NULL);
                return;
            }
            case MOS_KEY_ENTER:
                lv_textarea_add_char(w->obj, '\n');
                lv_refr_now(NULL);
                return;
            case MOS_KEY_CHAR:
                if (text != NULL) {
                    lv_textarea_add_text(w->obj, text);
                    lv_refr_now(NULL);
                }
                return;
            default:
                break;
        }
    }
    if (w != NULL && w->cb != NULL) {
        w->cb((void *)w->obj, MOS_EVENT_KEY, &event, w->ctx);
    }
    if (key == MOS_KEY_ESC) {
        if (g_focus != NULL) {
            lv_obj_remove_state(g_focus, LV_STATE_FOCUSED);
        }
        g_focus = NULL;
    }
    lv_refr_now(NULL);
}

/* ------------------------------------------------------------------ api table */

/* Native mReader is not part of the desktop app simulator, so the reading
 * context is deterministically the closed/no-active snapshot (same validation
 * and flags as the runtime). */
static uint32_t g_reading_revision;

static mos_result_t host_reading_context_get(void* host, mos_reading_context_t* out,
                                             uint32_t out_size) {
    (void)host;
    log_call("reading_context_get");
    if (out == NULL || out_size < (uint32_t)sizeof(mos_reading_context_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_READING_CONTEXT_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_reading_context_t) || out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_READING_CONTEXT_VERSION;
    out->revision = g_reading_revision;
    return MOS_OK;
}

/* Typed intent simulator service (P1-05). Mirrors the runtime validation and
 * single in-flight state without a package registry/handler UI: valid submits
 * stay PENDING with an owned payload copy; invalid/old tables degrade. */
static bool g_intent_pending;
static uint32_t g_intent_id;
static uint32_t g_intent_action;
static mos_intent_t g_intent_payload;
static bool g_intent_last_valid;
static uint32_t g_intent_last_id;
static uint32_t g_intent_last_action;
static uint32_t g_intent_last_outcome;
static uint32_t g_intent_next_id;

static bool sim_i_bounded(const char *text, size_t cap, size_t *len) {
    if (!text || cap == 0) return false;
    size_t i = 0;
    while (i < cap && text[i] != '\0') ++i;
    if (i >= cap) return false;
    if (len) *len = i;
    return true;
}

static bool sim_i_utf8(const char *text, size_t len) {
    const unsigned char *p = (const unsigned char *)text;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = p[i];
        if (c < 0x80) {
            if ((c < 0x20 && c != '\t' && c != '\n') || c == 0x7f) return false;
            continue;
        }
        size_t extra;
        unsigned char lo = 0x80, hi = 0xbf;
        if (c >= 0xc2 && c <= 0xdf) extra = 1;
        else if (c == 0xe0) { extra = 2; lo = 0xa0; }
        else if (c >= 0xe1 && c <= 0xec) extra = 2;
        else if (c == 0xed) { extra = 2; hi = 0x9f; }
        else if (c >= 0xee && c <= 0xef) extra = 2;
        else if (c == 0xf0) { extra = 3; lo = 0x90; }
        else if (c >= 0xf1 && c <= 0xf3) extra = 3;
        else if (c == 0xf4) { extra = 3; hi = 0x8f; }
        else return false;
        if (i + extra >= len || p[i + 1] < lo || p[i + 1] > hi) return false;
        for (size_t k = 2; k <= extra; ++k) {
            if (p[i + k] < 0x80 || p[i + k] > 0xbf) return false;
        }
        i += extra;
    }
    return true;
}

static bool sim_i_text(const char *text, size_t cap, bool required) {
    size_t len = 0;
    if (!sim_i_bounded(text, cap, &len)) return false;
    if (required && len == 0) return false;
    return len == 0 || sim_i_utf8(text, len);
}

static bool sim_i_date(const char *date) {
    size_t len = 0;
    if (!sim_i_bounded(date, MOS_INTENT_DATE_MAX + 1, &len) || len != 10) return false;
    for (int i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) { if (date[i] != '-') return false; }
        else if (date[i] < '0' || date[i] > '9') return false;
    }
    const int year = (date[0]-'0')*1000 + (date[1]-'0')*100 + (date[2]-'0')*10 + (date[3]-'0');
    const int month = (date[5]-'0')*10 + (date[6]-'0');
    const int day = (date[8]-'0')*10 + (date[9]-'0');
    static const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (year < 1 || month < 1 || month > 12 || day < 1) return false;
    int max = days[month - 1];
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) max = 29;
    return day <= max;
}

static bool sim_i_phone(const char *number) {
    size_t len = 0;
    if (!sim_i_bounded(number, MOS_INTENT_PHONE_MAX + 1, &len) || len < 3) return false;
    size_t i = number[0] == '+' ? 1 : 0;
    if (i >= len) return false;
    int digits = 0;
    for (; i < len; ++i) {
        if (number[i] < '0' || number[i] > '9') return false;
        ++digits;
    }
    return digits >= 3 && digits <= 20;
}

static bool sim_i_user_path(const char *path) {
    size_t len = 0;
    if (!sim_i_bounded(path, MOS_INTENT_PATH_MAX + 1, &len) || len == 0 ||
        strncmp(path, "user/", 5) != 0) return false;
    if (path[4] == '\0' || path[len - 1] == '/') return false;
    const char *seg = path + 5;
    for (size_t i = 5; i <= len; ++i) {
        char c = path[i];
        if (c == '/' || c == '\0') {
            size_t n = (size_t)((path + i) - seg);
            if (n == 0 || (n == 1 && seg[0] == '.') ||
                (n == 2 && seg[0] == '.' && seg[1] == '.')) return false;
            seg = path + i + 1;
            continue;
        }
        if (c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|' || (unsigned char)c < 0x20) return false;
    }
    return true;
}

static bool sim_i_notebook_note_path(const char *path) {
    static const char kPrefix[] = "user/notes/";
    const size_t prefix_len = sizeof(kPrefix) - 1;
    if (path == NULL || strncmp(path, kPrefix, prefix_len) != 0) return false;
    const size_t len = strlen(path);
    if (len <= prefix_len + 3) return false;
    if (strcmp(path + len - 3, ".md") != 0) return false;
    const char *leaf = strrchr(path, '/');
    if (leaf == NULL) return false;
    return strlen(leaf + 1) > 3;
}

static mos_result_t sim_intent_validate(const mos_intent_t *intent, uint32_t size) {
    if (!intent || size < sizeof(mos_intent_t)) return MOS_ERR_INVALID;
    if (intent->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (intent->struct_size != sizeof(mos_intent_t) || size != sizeof(mos_intent_t))
        return MOS_ERR_INVALID;
    if (intent->action < MOS_INTENT_OPEN_DAILY_NOTE ||
        intent->action > MOS_INTENT_EDIT_DAILY_NOTE) return MOS_ERR_UNSUPPORTED;
    if ((intent->flags & ~(uint32_t)(MOS_INTENT_FLAG_HAS_SOURCE |
                                     MOS_INTENT_FLAG_CREATE_NEW |
                                     MOS_INTENT_FLAG_RETURN_TO_ORIGIN)) != 0 ||
        intent->reserved0 != 0) return MOS_ERR_INVALID;
    if ((intent->flags & MOS_INTENT_FLAG_CREATE_NEW) != 0 &&
        intent->action != MOS_INTENT_EDIT_NOTE) return MOS_ERR_INVALID;
    if ((intent->flags & MOS_INTENT_FLAG_RETURN_TO_ORIGIN) != 0 &&
        intent->action != MOS_INTENT_EDIT_NOTE &&
        intent->action != MOS_INTENT_EDIT_DAILY_NOTE) return MOS_ERR_INVALID;
    if (!sim_i_text(intent->date, sizeof(intent->date), false) ||
        !sim_i_text(intent->path, sizeof(intent->path), false) ||
        !sim_i_text(intent->word, sizeof(intent->word), false) ||
        !sim_i_text(intent->definition, sizeof(intent->definition), false) ||
        !sim_i_text(intent->deck, sizeof(intent->deck), false) ||
        !sim_i_text(intent->number, sizeof(intent->number), false) ||
        !sim_i_text(intent->quote, sizeof(intent->quote), false)) return MOS_ERR_INVALID;
    if (intent->flags & MOS_INTENT_FLAG_HAS_SOURCE) {
        if (intent->source.version != MOS_READING_CONTEXT_VERSION) return MOS_ERR_UNSUPPORTED;
        if (intent->source.struct_size != sizeof(mos_reading_context_t)) return MOS_ERR_INVALID;
        if (!sim_i_text(intent->source.book_id, sizeof(intent->source.book_id), false) ||
            !sim_i_text(intent->source.title, sizeof(intent->source.title), false) ||
            !sim_i_text(intent->source.author, sizeof(intent->source.author), false) ||
            !sim_i_text(intent->source.chapter_title, sizeof(intent->source.chapter_title), false) ||
            !sim_i_text(intent->source.quote, sizeof(intent->source.quote), false))
            return MOS_ERR_INVALID;
    }
    switch (intent->action) {
        case MOS_INTENT_OPEN_DAILY_NOTE:
            return sim_i_date(intent->date) ? MOS_OK : MOS_ERR_INVALID;
        case MOS_INTENT_OPEN_PATH:
        case MOS_INTENT_ATTACH_VOICE_NOTE:
        case MOS_INTENT_OPEN_FILE:
            return sim_i_user_path(intent->path) ? MOS_OK : MOS_ERR_INVALID;
        case MOS_INTENT_OPEN_BOOK:
            if (!sim_i_user_path(intent->path) || intent->chapter_index < -1)
                return MOS_ERR_INVALID;
            return MOS_OK;
        case MOS_INTENT_LOOKUP_WORD:
            return intent->word[0] ? MOS_OK : MOS_ERR_INVALID;
        case MOS_INTENT_CREATE_FLASHCARD:
            return (intent->word[0] && intent->definition[0]) ? MOS_OK : MOS_ERR_INVALID;
        case MOS_INTENT_DIAL:
        case MOS_INTENT_OPEN_SMS_THREAD:
            return sim_i_phone(intent->number) ? MOS_OK : MOS_ERR_INVALID;
        case MOS_INTENT_EDIT_NOTE:
            return (intent->path[0] != '\0' && sim_i_user_path(intent->path) &&
                    sim_i_notebook_note_path(intent->path)) ? MOS_OK : MOS_ERR_INVALID;
        case MOS_INTENT_EDIT_DAILY_NOTE:
            return sim_i_date(intent->date) ? MOS_OK : MOS_ERR_INVALID;
        default:
            return MOS_ERR_UNSUPPORTED;
    }
}

static void sim_intent_reset(void) {
    g_intent_pending = false;
    g_intent_id = 0;
    g_intent_action = 0;
    memset(&g_intent_payload, 0, sizeof(g_intent_payload));
    g_intent_last_valid = false;
    g_intent_last_id = 0;
    g_intent_last_action = 0;
    g_intent_last_outcome = 0;
    g_intent_next_id = 0;
}

static void sim_fill_result(mos_intent_result_t *out, uint32_t id, uint32_t action,
                            uint32_t state, uint32_t outcome) {
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_INTENT_VERSION;
    out->request_id = id;
    out->action = action;
    out->state = state;
    out->outcome = outcome;
    const char *detail = state == MOS_INTENT_STATE_PENDING ? "pending" :
                         state == MOS_INTENT_STATE_IDLE ? "idle" :
                         (outcome == MOS_INTENT_OUTCOME_OK ? "Done" : "Unavailable");
    snprintf(out->detail, sizeof(out->detail), "%s", detail);
}

static mos_result_t host_intent_submit(void *host, const mos_intent_t *intent,
                                       uint32_t intent_size, uint32_t *request_id_out) {
    (void)host;
    log_call("intent_submit");
    if (!request_id_out) return MOS_ERR_INVALID;
    if (g_intent_pending) return MOS_ERR_BUSY;
    const mos_result_t rc = sim_intent_validate(intent, intent_size);
    if (rc != MOS_OK) return rc;
    g_intent_pending = true;
    ++g_intent_next_id;
    if (g_intent_next_id == 0 || g_intent_next_id == g_intent_last_id) ++g_intent_next_id;
    if (g_intent_next_id == 0) g_intent_next_id = 1;
    g_intent_id = g_intent_next_id;
    g_intent_action = intent->action;
    g_intent_payload = *intent;
    g_intent_payload.struct_size = (uint32_t)sizeof(mos_intent_t);
    g_intent_payload.version = MOS_INTENT_VERSION;
    g_intent_last_valid = false;
    *request_id_out = g_intent_id;
    return MOS_OK;
}

static mos_result_t host_intent_status(void *host, mos_intent_result_t *out,
                                       uint32_t out_size) {
    (void)host;
    log_call("intent_status");
    if (!out || out_size < sizeof(mos_intent_result_t)) return MOS_ERR_INVALID;
    if (out->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != sizeof(mos_intent_result_t) || out->struct_size != out_size)
        return MOS_ERR_INVALID;
    if (g_intent_pending) {
        sim_fill_result(out, g_intent_id, g_intent_action, MOS_INTENT_STATE_PENDING,
                        MOS_INTENT_OUTCOME_NONE);
    } else if (g_intent_last_valid) {
        sim_fill_result(out, g_intent_last_id, g_intent_last_action,
                        MOS_INTENT_STATE_DONE, g_intent_last_outcome);
    } else {
        sim_fill_result(out, 0, 0, MOS_INTENT_STATE_IDLE, MOS_INTENT_OUTCOME_NONE);
    }
    return MOS_OK;
}

static mos_result_t host_intent_take(void *host, uint32_t request_id, mos_intent_t *out,
                                     uint32_t out_size) {
    (void)host;
    log_call("intent_take");
    if (!out || out_size < sizeof(mos_intent_t)) return MOS_ERR_INVALID;
    if (out->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != sizeof(mos_intent_t) || out->struct_size != out_size)
        return MOS_ERR_INVALID;
    if (!g_intent_pending || request_id != g_intent_id) return MOS_ERR_INVALID;
    /* The simulator's foreground app is the source, never the registered handler. */
    return MOS_ERR_DENIED;
}

static mos_result_t host_intent_finish(void *host, uint32_t request_id, uint32_t outcome) {
    (void)host;
    log_call("intent_finish");
    if (outcome == MOS_INTENT_OUTCOME_NONE || outcome > MOS_INTENT_OUTCOME_FAILED)
        return MOS_ERR_INVALID;
    if (!g_intent_pending || request_id != g_intent_id) return MOS_ERR_INVALID;
    (void)g_intent_payload;
    return MOS_ERR_DENIED;
}

/* ------------------------------------------------------- audio + session */
/* Deterministic host audio service/session for simulator parity (P1-03a).
 * There is no real decoder or I2S timing in the desktop simulator: state
 * transitions, validation, source replacement/remembered music, route and
 * volume, interruption masks and next/prev request counters mirror the
 * firmware service contract; position changes only via seek. */

typedef struct {
    uint32_t source;
    uint32_t state;
    uint32_t route;
    int32_t volume;
    uint32_t position_ms;
    uint32_t duration_ms;
    bool user_paused;
    char path[MOS_AUDIO_SESSION_PATH_MAX + 1];
    char title[MOS_AUDIO_SESSION_TITLE_MAX + 1];
} sim_audio_track_t;

typedef struct {
    uint32_t count, index;
    char paths[MOS_AUDIO_QUEUE_MAX_ENTRIES][MOS_AUDIO_QUEUE_PATH_MAX + 1];
    char titles[MOS_AUDIO_QUEUE_MAX_ENTRIES][MOS_AUDIO_QUEUE_TITLE_MAX + 1];
} sim_audio_queue_t;

typedef struct {
    sim_audio_track_t active;
    sim_audio_track_t remembered;
    sim_audio_queue_t music_queue, book_queue;
    bool music_available;
    uint32_t interruptions;
    uint32_t next_request;
    uint32_t prev_request;
    uint32_t revision;
    bool loop_on;
    uint32_t loop_start_ms;
    bool obs_ready;
    bool obs_error;
    char obs_error_text[MOS_AUDIO_SESSION_ERROR_MAX + 1];
    char track[MOS_AUDIO_SESSION_PATH_MAX + 1];
} sim_audio_state_t;

static sim_audio_state_t g_audio;

/* Deterministic microphone capture state (P1-04), matching the host mocks:
 * a 40 ms WAV byte clock per snapshot, a deterministic level and scripted
 * storage failures ("nosd"/"full" -> IO, "denied" -> DENIED, "busy" -> BUSY,
 * ".err" -> starts then ERROR "storage write failed"). */
typedef struct {
    int state;
    char path[MOS_MICROPHONE_PATH_MAX + 1];
    uint32_t elapsed_ms;
    uint32_t level;
    uint32_t flags;
    char error[MOS_MICROPHONE_ERROR_MAX + 1];
    bool active;
} sim_mic_state_t;

static sim_mic_state_t g_mic;

static void sim_mic_reset(void) {
    memset(&g_mic, 0, sizeof(g_mic));
    g_mic.state = MOS_MICROPHONE_IDLE;
}

static void sim_audio_reset(void) {
    memset(&g_audio, 0, sizeof(g_audio));
    g_audio.active.route = MOS_AUDIO_ROUTE_LOCAL;
    g_audio.active.volume = 70;
    g_audio.revision = 1;
}

static void sim_audio_bump(void) {
    if (++g_audio.revision == 0) {
        ++g_audio.revision;
    }
}

static bool sim_audio_text_ok(const char *text, size_t max_content) {
    if (text == NULL) return false;
    size_t n = 0;
    while (text[n] != '\0') {
        ++n;
        if (n > max_content) return false;
    }
    return true;
}

static void sim_audio_title_from_path(const char *path, char *out, size_t cap) {
    const char *base = path != NULL ? path : "";
    const char *slash = strrchr(base, '/');
    if (slash != NULL) base = slash + 1;
    size_t n = 0;
    while (base[n] != '\0' && n + 1 < cap) ++n;
    memcpy(out, base, n);
    out[n] = '\0';
}

static sim_audio_queue_t *sim_audio_queue_for(uint32_t source) {
    if (source == MOS_AUDIO_SOURCE_MUSIC) return &g_audio.music_queue;
    if (source == MOS_AUDIO_SOURCE_BOOK) return &g_audio.book_queue;
    return NULL;
}

/* Activate owned queue entry `index` for `source`, applying the same
 * remembered-Music/observed-error rules as a direct start. Does not increment
 * the next/prev counters (EOF advance uses this too). */
static bool sim_audio_activate_entry(uint32_t source, uint32_t index) {
    sim_audio_queue_t *q = sim_audio_queue_for(source);
    if (q == NULL || index >= q->count) return false;
    char path[MOS_AUDIO_SESSION_PATH_MAX + 1];
    char title[MOS_AUDIO_SESSION_TITLE_MAX + 1];
    snprintf(path, sizeof(path), "%s", q->paths[index]);
    snprintf(title, sizeof(title), "%s", q->titles[index]);
    if (g_audio.active.source == MOS_AUDIO_SOURCE_MUSIC && source != MOS_AUDIO_SOURCE_MUSIC) {
        g_audio.remembered = g_audio.active;
        g_audio.music_available = true;
    } else if (source == MOS_AUDIO_SOURCE_MUSIC) {
        memset(&g_audio.remembered, 0, sizeof(g_audio.remembered));
        g_audio.music_available = false;
    }
    sim_audio_track_t next;
    memset(&next, 0, sizeof(next));
    next.source = source;
    next.state = MOS_AUDIO_PLAYBACK_PLAYING;
    next.route = g_audio.active.route;
    next.volume = g_audio.active.volume;
    snprintf(next.path, sizeof(next.path), "%s", path);
    snprintf(next.title, sizeof(next.title), "%s", title);
    g_audio.active = next;
    snprintf(g_audio.track, sizeof(g_audio.track), "%s", path);
    g_audio.loop_on = false;
    g_audio.loop_start_ms = 0;
    q->index = index;
    g_audio.obs_ready = false;
    g_audio.obs_error = strstr(path, ".bad") != NULL || strstr(path, "bad.mp3") != NULL;
    snprintf(g_audio.obs_error_text, sizeof(g_audio.obs_error_text), "%s",
             g_audio.obs_error ? "cannot open MP3" : "");
    sim_audio_bump();
    return true;
}

static mos_result_t sim_audio_start(const char *path, const char *title, uint32_t source,
                                    uint32_t flags) {
    if (path == NULL || path[0] == '\0' ||
        source < (uint32_t)MOS_AUDIO_SOURCE_MUSIC ||
        source > (uint32_t)MOS_AUDIO_SOURCE_VOICE ||
        (flags & ~(uint32_t)MOS_AUDIO_LOOP) != 0) {
        return MOS_ERR_INVALID;
    }
    if (!sim_audio_text_ok(path, MOS_AUDIO_SESSION_PATH_MAX)) {
        return MOS_ERR_INVALID;
    }
    char derived[MOS_AUDIO_SESSION_TITLE_MAX + 1];
    const char *effective_title = title;
    if (effective_title == NULL || effective_title[0] == '\0') {
        sim_audio_title_from_path(path, derived, sizeof(derived));
        effective_title = derived;
    }
    if (!sim_audio_text_ok(effective_title, MOS_AUDIO_SESSION_TITLE_MAX)) {
        return MOS_ERR_INVALID;
    }
    if (g_audio.interruptions != 0) {
        return MOS_ERR_BUSY;
    }
    if (g_audio.active.source == MOS_AUDIO_SOURCE_MUSIC &&
        source != MOS_AUDIO_SOURCE_MUSIC) {
        g_audio.remembered = g_audio.active;
        g_audio.music_available = true;
    } else if (source == MOS_AUDIO_SOURCE_MUSIC) {
        memset(&g_audio.remembered, 0, sizeof(g_audio.remembered));
        g_audio.music_available = false;
    }
    /* An explicit single-track play replaces that source's owned queue. */
    {
        sim_audio_queue_t *q = sim_audio_queue_for(source);
        if (q != NULL) memset(q, 0, sizeof(*q));
    }
    sim_audio_track_t next;
    memset(&next, 0, sizeof(next));
    next.source = source;
    next.state = MOS_AUDIO_PLAYBACK_PLAYING;
    next.route = g_audio.active.route;
    next.volume = g_audio.active.volume;
    next.user_paused = false;
    snprintf(next.path, sizeof(next.path), "%s", path);
    snprintf(next.title, sizeof(next.title), "%s", effective_title);
    g_audio.active = next;
    snprintf(g_audio.track, sizeof(g_audio.track), "%s", path);
    g_audio.loop_on = (flags & MOS_AUDIO_LOOP) != 0;
    g_audio.loop_start_ms = 0;
    g_audio.obs_ready = false;
    if (source == MOS_AUDIO_SOURCE_VOICE) {
        /* Deterministic WAV parity: Voice opens the canonical 16 kHz mono
         * 16-bit WAV reader; a non-.wav name or ".bad" is observed ERROR. */
        const size_t len = strlen(path);
        const bool wav = len >= 4 && strcmp(path + len - 4, ".wav") == 0;
        g_audio.obs_error = !wav || strstr(path, ".bad") != NULL ||
                            strstr(path, "bad.wav") != NULL;
        snprintf(g_audio.obs_error_text, sizeof(g_audio.obs_error_text), "%s",
                 g_audio.obs_error ? (wav ? "bad WAV header" : "unsupported WAV format") : "");
    } else {
        g_audio.obs_error = strstr(path, ".bad") != NULL || strstr(path, "bad.mp3") != NULL;
        snprintf(g_audio.obs_error_text, sizeof(g_audio.obs_error_text), "%s",
                 g_audio.obs_error ? "cannot open MP3" : "");
    }
    sim_audio_bump();
    return MOS_OK;
}

static int32_t host_audio_play_session(void *host, const char *path, const char *title,
                                       uint32_t source, uint32_t flags) {
    (void)host;
    log_call("audio_play_session");
    return sim_audio_start(path, title, source, flags);
}

static int32_t host_audio_play(void *host, const char *path, uint32_t flags) {
    (void)host;
    log_call("audio_play");
    return sim_audio_start(path, NULL, MOS_AUDIO_SOURCE_MUSIC, flags);
}

static int32_t host_audio_pause(void *host) {
    (void)host;
    log_call("audio_pause");
    if (g_audio.active.source == MOS_AUDIO_SOURCE_NONE ||
        g_audio.active.state == MOS_AUDIO_PLAYBACK_IDLE) {
        return MOS_ERR_INVALID;
    }
    if (g_audio.obs_error) return MOS_ERR_IO;
    if (g_audio.active.state == MOS_AUDIO_PLAYBACK_PAUSED && g_audio.active.user_paused) {
        return MOS_ERR_INVALID;
    }
    g_audio.active.user_paused = true;
    g_audio.active.state = MOS_AUDIO_PLAYBACK_PAUSED;
    sim_audio_bump();
    return MOS_OK;
}

static int32_t host_audio_resume(void *host) {
    (void)host;
    log_call("audio_resume");
    if (g_audio.active.source == MOS_AUDIO_SOURCE_NONE ||
        g_audio.active.state == MOS_AUDIO_PLAYBACK_IDLE) {
        return MOS_ERR_INVALID;
    }
    if (g_audio.obs_error) return MOS_ERR_IO;
    if (g_audio.interruptions != 0) {
        return MOS_ERR_BUSY;
    }
    if (g_audio.active.state == MOS_AUDIO_PLAYBACK_PLAYING) {
        return MOS_ERR_INVALID;
    }
    g_audio.active.user_paused = false;
    g_audio.active.state = MOS_AUDIO_PLAYBACK_PLAYING;
    sim_audio_bump();
    return MOS_OK;
}

static int32_t host_audio_stop(void *host) {
    (void)host;
    log_call("audio_stop");
    if (g_audio.active.source != MOS_AUDIO_SOURCE_NONE) {
        const uint32_t route = g_audio.active.route;
        const int32_t volume = g_audio.active.volume;
        memset(&g_audio.active, 0, sizeof(g_audio.active));
        g_audio.active.route = route;
        g_audio.active.volume = volume;
        sim_audio_bump();
    }
    return MOS_OK;
}

static int32_t host_audio_seek_ms(void *host, uint32_t position_ms) {
    (void)host;
    log_call("audio_seek_ms");
    if (g_audio.active.source == MOS_AUDIO_SOURCE_NONE ||
        g_audio.active.state == MOS_AUDIO_PLAYBACK_IDLE) {
        return MOS_ERR_INVALID;
    }
    if (g_audio.obs_error) return MOS_ERR_IO;
    if (g_audio.interruptions != 0) {
        return MOS_ERR_BUSY;
    }
    if (position_ms == UINT32_MAX) {
        /* Deterministic simulator EOF convention (no decoder timing): a seek to
         * the end completes the current entry. An owned queue advances to its
         * next copied entry (observed STARTING); the last entry ends the
         * session exactly like a real last-entry EOF. */
        if (g_audio.loop_on) {
            g_audio.active.position_ms = 0;
            g_audio.active.state = MOS_AUDIO_PLAYBACK_PLAYING;
            sim_audio_bump();
            return MOS_OK;
        }
        sim_audio_queue_t *q = sim_audio_queue_for(g_audio.active.source);
        if (q != NULL && q->count > 0 && q->index + 1 < q->count) {
            if (!sim_audio_activate_entry(g_audio.active.source, q->index + 1)) {
                return MOS_ERR_INVALID;
            }
            return MOS_OK;
        }
        g_audio.active.state = MOS_AUDIO_PLAYBACK_IDLE;
        g_audio.active.position_ms = g_audio.active.duration_ms;
        g_audio.obs_ready = true;
        sim_audio_bump();
        return MOS_OK;
    }
    if (g_audio.active.duration_ms != 0 && position_ms > g_audio.active.duration_ms) {
        position_ms = g_audio.active.duration_ms;
    }
    g_audio.active.position_ms = position_ms;
    sim_audio_bump();
    return MOS_OK;
}

static int32_t host_audio_volume(void *host, int32_t percent) {
    (void)host;
    log_call("audio_volume");
    if (percent < 0 || percent > 100) {
        return MOS_ERR_INVALID;
    }
    if (g_audio.active.volume != percent) {
        g_audio.active.volume = percent;
        sim_audio_bump();
    }
    return MOS_OK;
}

static int32_t host_audio_route(void *host, uint32_t route) {
    (void)host;
    log_call("audio_route");
    if (route != MOS_AUDIO_ROUTE_LOCAL && route != MOS_AUDIO_ROUTE_BT) {
        return MOS_ERR_INVALID;
    }
    if (g_audio.interruptions != 0) {
        return MOS_ERR_BUSY;
    }
    if (g_audio.active.route != route) {
        g_audio.active.route = route;
        sim_audio_bump();
    }
    return MOS_OK;
}

static int32_t host_audio_info(void *host, mos_audio_info_t *out) {
    (void)host;
    log_call("audio_info");
    if (out == NULL) {
        return MOS_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));
    if (g_audio.active.source != MOS_AUDIO_SOURCE_NONE) {
        if (g_audio.obs_error) {
            out->state = MOS_AUDIO_ERROR;
        } else if (!g_audio.obs_ready) {
            out->state = MOS_AUDIO_IDLE; /* STARTING is never reported as PLAYING */
        } else if (g_audio.active.state == MOS_AUDIO_PLAYBACK_PLAYING) {
            out->state = MOS_AUDIO_PLAYING;
        } else if (g_audio.active.state == MOS_AUDIO_PLAYBACK_PAUSED) {
            out->state = MOS_AUDIO_PAUSED;
        } else {
            out->state = MOS_AUDIO_IDLE;
        }
    } else {
        out->state = MOS_AUDIO_IDLE;
    }
    out->position_ms = g_audio.active.position_ms;
    out->duration_ms = g_audio.active.duration_ms;
    out->route = g_audio.active.route;
    out->volume = g_audio.active.volume;
    out->track = g_audio.track;
    return MOS_OK;
}

static mos_result_t host_audio_session_info(void *host, mos_audio_session_t *out,
                                            uint32_t out_size) {
    (void)host;
    log_call("audio_session_info");
    if (out == NULL || out_size < (uint32_t)sizeof(mos_audio_session_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_AUDIO_SESSION_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_audio_session_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    mos_audio_session_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_AUDIO_SESSION_VERSION;
    const sim_audio_track_t *t = &g_audio.active;
    snap.revision = g_audio.revision;
    snap.source = t->source;
    if (t->source == MOS_AUDIO_SOURCE_NONE) {
        snap.state = MOS_AUDIO_PLAYBACK_IDLE;
    } else if (g_audio.obs_error) {
        snap.state = MOS_AUDIO_PLAYBACK_ERROR;
        snprintf(snap.error, sizeof(snap.error), "%s", g_audio.obs_error_text);
    } else if (!g_audio.obs_ready) {
        snap.state = MOS_AUDIO_PLAYBACK_STARTING;
    } else {
        snap.state = t->state;
    }
    snap.route = t->route;
    snap.volume = t->volume;
    snap.position_ms = t->position_ms;
    snap.duration_ms = t->duration_ms;
    snap.interruptions = g_audio.interruptions;
    snap.next_request = g_audio.next_request;
    snap.prev_request = g_audio.prev_request;
    if (t->user_paused) snap.flags |= MOS_AUDIO_SESSION_FLAG_USER_PAUSED;
    if (g_audio.music_available) snap.flags |= MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED;
    if (g_audio.interruptions != 0) snap.flags |= MOS_AUDIO_SESSION_FLAG_INTERRUPTED;
    if (t->source != MOS_AUDIO_SOURCE_NONE && snap.state == MOS_AUDIO_PLAYBACK_IDLE &&
        t->state == MOS_AUDIO_PLAYBACK_IDLE) {
        snap.flags |= MOS_AUDIO_SESSION_FLAG_ENDED;
    }
    memcpy(snap.title, t->title, sizeof(snap.title));
    memcpy(snap.path, t->path, sizeof(snap.path));
    memcpy(out, &snap, sizeof(snap));
    /* Deterministic simulator decoder completion: the first snapshot after a
     * valid start observes STARTING; the next observes the decoded state. */
    if (t->source != MOS_AUDIO_SOURCE_NONE && !g_audio.obs_ready && !g_audio.obs_error) {
        g_audio.obs_ready = true;
        sim_audio_bump();
    }
    return MOS_OK;
}

static int32_t host_audio_restore_music(void *host) {
    (void)host;
    log_call("audio_restore_music");
    if (!g_audio.music_available) {
        return MOS_ERR_INVALID;
    }
    if (g_audio.interruptions != 0) {
        return MOS_ERR_BUSY;
    }
    const uint32_t route = g_audio.active.route;
    const int32_t volume = g_audio.active.volume;
    g_audio.active = g_audio.remembered;
    g_audio.active.route = route;
    g_audio.active.volume = volume;
    g_audio.active.state = g_audio.active.user_paused ? MOS_AUDIO_PLAYBACK_PAUSED
                                                      : MOS_AUDIO_PLAYBACK_PLAYING;
    memset(&g_audio.remembered, 0, sizeof(g_audio.remembered));
    g_audio.music_available = false;
    g_audio.obs_ready = false;
    g_audio.obs_error = false;
    g_audio.obs_error_text[0] = '\0';
    sim_audio_bump();
    return MOS_OK;
}

static int32_t host_audio_next(void *host) {
    (void)host;
    log_call("audio_next");
    sim_audio_queue_t *q = sim_audio_queue_for(g_audio.active.source);
    if (q == NULL || q->count == 0) return MOS_ERR_UNSUPPORTED;
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (q->index + 1 >= q->count) return MOS_ERR_INVALID;
    if (!sim_audio_activate_entry(g_audio.active.source, q->index + 1)) {
        return MOS_ERR_INVALID;
    }
    ++g_audio.next_request;
    return MOS_OK;
}

static int32_t host_audio_prev(void *host) {
    (void)host;
    log_call("audio_prev");
    sim_audio_queue_t *q = sim_audio_queue_for(g_audio.active.source);
    if (q == NULL || q->count == 0) return MOS_ERR_UNSUPPORTED;
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (q->index == 0) return MOS_ERR_INVALID;
    if (!sim_audio_activate_entry(g_audio.active.source, q->index - 1)) {
        return MOS_ERR_INVALID;
    }
    ++g_audio.prev_request;
    return MOS_OK;
}

static int32_t host_audio_queue_set(void *host, const mos_audio_queue_t *queue,
                                    uint32_t queue_size, uint32_t source, uint32_t flags) {
    (void)host;
    log_call("audio_queue_set");
    if (queue == NULL || queue_size < (uint32_t)sizeof(mos_audio_queue_t) ||
        queue->struct_size != (uint32_t)sizeof(mos_audio_queue_t) ||
        queue->struct_size != queue_size) {
        return MOS_ERR_INVALID;
    }
    if (queue->version != MOS_AUDIO_QUEUE_VERSION) return MOS_ERR_UNSUPPORTED;
    if (source < (uint32_t)MOS_AUDIO_SOURCE_MUSIC ||
        source > (uint32_t)MOS_AUDIO_SOURCE_VOICE || flags != 0 ||
        queue->count > MOS_AUDIO_QUEUE_MAX_ENTRIES ||
        (queue->count > 0 && queue->start_index >= queue->count)) {
        return MOS_ERR_INVALID;
    }
    if (source == (uint32_t)MOS_AUDIO_SOURCE_VOICE) return MOS_ERR_UNSUPPORTED;
    sim_audio_queue_t *q = sim_audio_queue_for(source);
    if (q == NULL) return MOS_ERR_UNSUPPORTED;
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
    sim_audio_queue_t next;
    memset(&next, 0, sizeof(next));
    next.count = queue->count;
    next.index = queue->count > 0 ? queue->start_index : 0;
    for (uint32_t i = 0; i < queue->count; ++i) {
        if (queue->paths[i][0] == '\0' ||
            !sim_audio_text_ok(queue->paths[i], MOS_AUDIO_QUEUE_PATH_MAX)) {
            return MOS_ERR_INVALID;
        }
        char derived[MOS_AUDIO_QUEUE_TITLE_MAX + 1];
        const char *title = queue->titles[i];
        if (title[0] == '\0') {
            sim_audio_title_from_path(queue->paths[i], derived, sizeof(derived));
            title = derived;
        }
        if (!sim_audio_text_ok(title, MOS_AUDIO_QUEUE_TITLE_MAX)) return MOS_ERR_INVALID;
        snprintf(next.paths[i], sizeof(next.paths[i]), "%s", queue->paths[i]);
        snprintf(next.titles[i], sizeof(next.titles[i]), "%s", title);
    }
    *q = next;
    sim_audio_bump();
    return MOS_OK;
}

static int32_t host_audio_queue_start(void *host, uint32_t source, uint32_t index) {
    (void)host;
    log_call("audio_queue_start");
    if (source < (uint32_t)MOS_AUDIO_SOURCE_MUSIC ||
        source > (uint32_t)MOS_AUDIO_SOURCE_VOICE) {
        return MOS_ERR_INVALID;
    }
    if (source == (uint32_t)MOS_AUDIO_SOURCE_VOICE) return MOS_ERR_UNSUPPORTED;
    sim_audio_queue_t *q = sim_audio_queue_for(source);
    if (q == NULL || q->count == 0 || index >= q->count) return MOS_ERR_INVALID;
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (!sim_audio_activate_entry(source, index)) return MOS_ERR_INVALID;
    return MOS_OK;
}

static mos_result_t host_audio_queue_info(void *host, mos_audio_queue_info_t *out,
                                          uint32_t out_size) {
    (void)host;
    log_call("audio_queue_info");
    if (out == NULL || out_size < (uint32_t)sizeof(mos_audio_queue_info_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_AUDIO_QUEUE_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_audio_queue_info_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    mos_audio_queue_info_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_AUDIO_QUEUE_VERSION;
    snap.source = g_audio.active.source;
    sim_audio_queue_t *q = sim_audio_queue_for(g_audio.active.source);
    if (q != NULL) {
        snap.count = q->count;
        snap.index = q->index;
    }
    *out = snap;
    return MOS_OK;
}

/* --------------------------------------------------- microphone capture */
static int32_t host_audio_mic_start(void *host, const char *path, uint32_t flags) {
    (void)host;
    log_call("audio_mic_start");
    if (path == NULL || path[0] == '\0' || flags != 0 ||
        !sim_audio_text_ok(path, MOS_MICROPHONE_PATH_MAX)) {
        return MOS_ERR_INVALID;
    }
    if (strstr(path, "nosd") != NULL || strstr(path, "full") != NULL) return MOS_ERR_IO;
    if (strstr(path, "denied") != NULL) return MOS_ERR_DENIED;
    if (strstr(path, "busy") != NULL) return MOS_ERR_BUSY;
    if (g_mic.active) return MOS_ERR_BUSY;
    memset(&g_mic, 0, sizeof(g_mic));
    snprintf(g_mic.path, sizeof(g_mic.path), "%s", path);
    g_mic.state = MOS_MICROPHONE_RECORDING;
    g_mic.active = true;
    return MOS_OK;
}

static int32_t host_audio_mic_info(void *host, mos_microphone_info_t *out, uint32_t out_size) {
    (void)host;
    log_call("audio_mic_info");
    if (out == NULL || out_size < (uint32_t)sizeof(mos_microphone_info_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_MICROPHONE_INFO_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_microphone_info_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    if (g_mic.active && g_mic.state == MOS_MICROPHONE_RECORDING) {
        if (g_mic.elapsed_ms < MOS_MICROPHONE_MAX_MS) {
            g_mic.elapsed_ms += 40;
            if (g_mic.elapsed_ms > MOS_MICROPHONE_MAX_MS) {
                g_mic.elapsed_ms = MOS_MICROPHONE_MAX_MS;
            }
        }
        g_mic.level = 1200u + (g_mic.elapsed_ms % 4000u);
        if (strstr(g_mic.path, ".err") != NULL && g_mic.elapsed_ms >= 80) {
            g_mic.active = false;
            g_mic.state = MOS_MICROPHONE_ERROR;
            g_mic.level = 0;
            snprintf(g_mic.error, sizeof(g_mic.error), "%s", "storage write failed");
        } else if (g_mic.elapsed_ms >= MOS_MICROPHONE_MAX_MS) {
            g_mic.active = false;
            g_mic.state = MOS_MICROPHONE_FINISHED;
            g_mic.level = 0;
        }
    }
    mos_microphone_info_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_MICROPHONE_INFO_VERSION;
    snap.state = (uint32_t)g_mic.state;
    snap.flags = g_mic.flags;
    snap.elapsed_ms = g_mic.elapsed_ms;
    snap.max_ms = MOS_MICROPHONE_MAX_MS;
    snap.level = g_mic.state == MOS_MICROPHONE_RECORDING ? g_mic.level : 0;
    snprintf(snap.path, sizeof(snap.path), "%s", g_mic.path);
    if (g_mic.state == MOS_MICROPHONE_ERROR) {
        snprintf(snap.error, sizeof(snap.error), "%s", g_mic.error);
    }
    memcpy(out, &snap, sizeof(snap));
    return MOS_OK;
}

static int32_t host_audio_mic_pause(void *host, bool paused) {
    (void)host;
    log_call("audio_mic_pause");
    if (!g_mic.active) return MOS_ERR_INVALID;
    g_mic.state = paused ? MOS_MICROPHONE_PAUSED : MOS_MICROPHONE_RECORDING;
    return MOS_OK;
}

static int32_t host_audio_mic_stop(void *host) {
    (void)host;
    log_call("audio_mic_stop");
    if (g_mic.active) {
        g_mic.active = false;
        g_mic.state = MOS_MICROPHONE_FINISHED;
        g_mic.level = 0;
        g_mic.error[0] = '\0';
    }
    return MOS_OK; /* idempotent */
}

static struct mos_api g_api_table = {
    .abi_version = MOS_ABI_VERSION,
    .struct_size = sizeof(struct mos_api),
    .caps = MOS_CAP_UI | MOS_CAP_CANVAS | MOS_CAP_FONTS | MOS_CAP_TOUCH | MOS_CAP_KEYBOARD | MOS_CAP_STORAGE |
            MOS_CAP_SHARED_FS | MOS_CAP_TASKS | MOS_CAP_POWER | MOS_CAP_NOTIFY | MOS_CAP_DIALOGS |
            MOS_CAP_SECRETS | MOS_CAP_READING_CONTEXT | MOS_CAP_INTENTS |
            MOS_CAP_INTENT_NOTE_HANDOFF | MOS_CAP_FILE_EXCLUSIVE |
            MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION | MOS_CAP_AUDIO_QUEUE | MOS_CAP_LOCAL_TIME |
            MOS_CAP_MICROPHONE,
    .language = "en-US",
    .root = host_root,
    .label = host_label,
    .button = host_button,
    .text_area = host_text_area,
    .list = host_list,
    .list_row_add = host_list_row_add,
    .image = host_image,
    .canvas = host_canvas,
    .set_text = host_set_text,
    .get_text = host_get_text,
    .set_style = host_set_style,
    .set_enabled = host_set_enabled,
    .set_visible = host_set_visible,
    .set_rect = host_set_rect,
    .clear = host_clear,
    .destroy = host_destroy,
    .invalidate = host_invalidate,
    .get_cursor = host_get_cursor,
    .set_cursor = host_set_cursor,
    .insert_text = host_insert_text,
    .replace_text = host_replace_text,
    .focus = host_focus,
    .show_keyboard = host_show_keyboard,
    .dialog_message = host_dialog_message,
    .dialog_confirm = host_dialog_confirm,
    .toast = host_toast,
    .font_load = host_font_load,
    .font_free = host_font_free,
    .text_measure = host_text_measure,
    .text_wrap = host_text_wrap,
    .canvas_clear = host_canvas_clear,
    .canvas_pixel = host_canvas_pixel,
    .canvas_line = host_canvas_line,
    .canvas_rect = host_canvas_rect,
    .canvas_text = host_canvas_text,
    .canvas_blit = host_canvas_blit,
    .canvas_commit = host_canvas_commit,
    .file_open = host_file_open,
    .file_read = host_file_read,
    .file_write = host_file_write,
    .file_seek = host_file_seek,
    .file_size = host_file_size,
    .file_close = host_file_close,
    .file_truncate = host_file_truncate,
    .file_remove = host_file_remove,
    .file_rename = host_file_rename,
    .dir_list = host_dir_list,
    .shared_read = host_shared_read,
    .time_epoch = host_time_epoch,
    .battery_percent = host_battery_percent,
    .notify = host_notify,
    .vibrate = host_vibrate,
    .keep_awake = host_keep_awake,
    .exit = host_exit,
    .setting_get = host_setting_get,
    .setting_set = host_setting_set,
    .task_spawn = host_task_spawn,
    .task_join = host_task_join,
    .mutex_create = host_mutex_create,
    .mutex_lock = host_mutex_lock,
    .mutex_unlock = host_mutex_unlock,
    .sleep_ms = host_sleep_ms,
    .http_request = host_http_request,
    /* --- ABI 2.1 (appended; apps gate with MOS_HAS_FIELD) --- */
    .display_refresh = host_display_refresh,
    .dir_create = host_dir_create,
    .shared_read_at = host_shared_read_at,
    .secret_set = host_secret_set,
    .secret_get = host_secret_get,
    .secret_remove = host_secret_remove,
    .font_count = host_font_count,
    .font_name = host_font_name,
    .font_available = host_font_available,
    .http_request_ex = host_http_request_ex,
    .reading_context_get = host_reading_context_get,
    .intent_submit = host_intent_submit,
    .intent_status = host_intent_status,
    .intent_take = host_intent_take,
    .intent_finish = host_intent_finish,
    /* --- audio + service-owned session (P1-03) --- */
    .audio_play = host_audio_play,
    .audio_pause = host_audio_pause,
    .audio_resume = host_audio_resume,
    .audio_stop = host_audio_stop,
    .audio_seek_ms = host_audio_seek_ms,
    .audio_volume = host_audio_volume,
    .audio_route = host_audio_route,
    .audio_info = host_audio_info,
    .audio_play_session = host_audio_play_session,
    .audio_session_info = host_audio_session_info,
    .audio_restore_music = host_audio_restore_music,
    .audio_next = host_audio_next,
    .audio_prev = host_audio_prev,
    .audio_queue_set = host_audio_queue_set,
    .audio_queue_start = host_audio_queue_start,
    .audio_queue_info = host_audio_queue_info,
    .local_time_snapshot = host_local_time_snapshot,
    /* --- microphone capture (P1-04) --- */
    .audio_mic_start = host_audio_mic_start,
    .audio_mic_info = host_audio_mic_info,
    .audio_mic_pause = host_audio_mic_pause,
    .audio_mic_stop = host_audio_mic_stop,
};

const struct mos_api *sim_api_init(const sim_api_config *config) {
    g_api = g_api_table;
    g_api.width = config != NULL && config->width > 0 ? config->width : SIM_APP_WIDTH;
    g_api.height = config != NULL && config->height > 0 ? config->height : SIM_APP_HEIGHT;
    g_api.host_context = NULL;
    g_reading_revision = 0;
    sim_intent_reset();
    sim_audio_reset();
    sim_mic_reset();
    g_time_base = 1765000000;
    g_start_ms = now_ms();

    const char *data_dir = config != NULL && config->data_dir != NULL ? config->data_dir : "build/data";
    const char *app_id = config != NULL && config->app_id != NULL ? config->app_id : "app";
    snprintf(g_app_dir, sizeof(g_app_dir), "%s/%s", data_dir, app_id);
    snprintf(g_shared_dir, sizeof(g_shared_dir), "%s/shared", data_dir);
    snprintf(g_settings_path, sizeof(g_settings_path), "%s/settings.ini", data_dir);
    snprintf(g_secret_path, sizeof(g_secret_path), "%s/secrets/%s.ini", data_dir, app_id);
    make_dirs(g_app_dir);
    make_dirs(g_shared_dir);
    {
        char secret_dir[600];
        snprintf(secret_dir, sizeof(secret_dir), "%s/secrets", data_dir);
        make_dirs(secret_dir);
    }

    g_root = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all((lv_obj_t *)g_root);
    lv_obj_remove_flag((lv_obj_t *)g_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos((lv_obj_t *)g_root, 0, SIM_STATUS_BAR_HEIGHT);
    lv_obj_set_size((lv_obj_t *)g_root, g_api.width, g_api.height);

    g_pointer = lv_indev_create();
    lv_indev_set_type(g_pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(g_pointer, pointer_read_cb);

    g_keypad = lv_indev_create();
    lv_indev_set_type(g_keypad, LV_INDEV_TYPE_KEYPAD);
    (void)g_keypad;

    return &g_api;
}

void *sim_api_root(void) {
    return g_root;
}
