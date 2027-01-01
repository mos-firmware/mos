/* Native Reader: shell-owned screens around the built-in stock reader engine.
 *
 * The engine (components/reader) parses/paginates/rasterises; this file only
 * builds LVGL objects, handles touch and asks the shell display for clean
 * refreshes. No ELF app, no canvas loop, no per-app font stack.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include "esp_random.h"
#ifdef MOS_READER_AUTOTEST
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "misc/cache/instance/lv_image_cache.h"
#include "mos_reader.h"
#include "mos_runtime.h"
#include "mos_reading_context.h"
#include "mos_dictionary.h"
#include "mos_intents.h"
#include "mos_manifest.h"
#include "mos_services.h"
#include "mos_time_snapshot.h"
#include "shell_internal.h"
#include "shell_follow.h"
#ifdef MOS_READER_FLASHCARDS_AUTOTEST
#include "mos_rt.h"
#endif

#define R_TAG "mos.reader"
#define R_MAX_BOOKS 64
#define R_ROWS 6
static int s_margin = 24;
#define R_VIEW_X s_margin
#define R_VIEW_Y 16
#define R_VIEW_W (684 - 2 * s_margin)
#define R_VIEW_H 1064
#define R_FOOTER_Y 1094
#define R_FONT_DEFAULT 30
#define HL_MAX 11

static lv_obj_t* s_page;
static lv_obj_t* s_library;
static lv_obj_t* s_layer;
static lv_obj_t* s_image;
static lv_obj_t* s_footer;
static lv_obj_t* s_menu;
static lv_image_dsc_t s_dsc;
static mos_reader_book_t* s_books;
static int s_book_count;
static int s_lib_page;
static int s_font_size = R_FONT_DEFAULT;
static int s_typeface;
static lv_font_t s_reading_font;

static const int s_sizes[] = {18, 25, 28, 30, 36, 40, 44, 48, 56, 64};
#define SIZE_COUNT ((int)(sizeof(s_sizes) / sizeof(s_sizes[0])))
static lv_obj_t* s_field;
static char s_query[128];
static void editor_show(bool search);
static void covers_stop(void);
static const char* const s_faces[] = {"MiSans", "Montserrat", "Noto Serif", "Noto Sans"};
#define FACE_COUNT ((int)(sizeof(s_faces) / sizeof(s_faces[0])))
#define VECTOR_DIR "/sdcard/metalio/e-ink/fonts"
static const char* const s_catalog[] = {
#include "reader_catalog.inc"
};
static lv_timer_t* s_font_timer;
static char s_downloading[128];
typedef struct { char name[128]; int id; bool installed; } vector_entry_t;
static vector_entry_t* s_vectors;
static int s_vector_count, s_vector_page;
static char s_vector_name[128];

// Stable layout identity for saved highlights, independent of directory order.
static int vector_id(const char* name) {
    uint32_t h = 2166136261u;
    while (*name) h = (h ^ (uint8_t)*name++) * 16777619u;
    return (int)(h & 0x3fffffff) + FACE_COUNT;
}

static bool vector_name_ok(const char* name) {
    const char* ext = strrchr(name, '.');
    return name[0] != '.' && strlen(name) < sizeof(s_vector_name) &&
           !strpbrk(name, "/\\:") && ext && (!strcasecmp(ext, ".ttf") || !strcasecmp(ext, ".otf"));
}

static int vector_order(const void* a, const void* b) {
    return strcasecmp(((const vector_entry_t*)a)->name, ((const vector_entry_t*)b)->name);
}

static void scan_vectors(void) {
    s_vector_count = 0;
    DIR* dir = opendir(VECTOR_DIR);
    struct dirent* e;
    while (dir && (e = readdir(dir))) {
        if (e->d_type == DT_DIR || !vector_name_ok(e->d_name)) continue;
        if (s_vector_count % 16 == 0) {
            vector_entry_t* next = heap_caps_realloc(s_vectors, (s_vector_count+16)*sizeof(*next),
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!next) break;
            s_vectors = next;
        }
        vector_entry_t* entry = &s_vectors[s_vector_count++];
        strcpy(entry->name, e->d_name);
        entry->id = vector_id(entry->name);
        entry->installed = true;
    }
    if (dir) closedir(dir);
    vector_entry_t* more = heap_caps_realloc(s_vectors,
        (s_vector_count + sizeof(s_catalog)/sizeof(s_catalog[0])) * sizeof(*more),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (more) {
        s_vectors = more;
        for (unsigned i=0; i<sizeof(s_catalog)/sizeof(s_catalog[0]); ++i) {
            int j = 0;
            while (j < s_vector_count && strcasecmp(s_vectors[j].name, s_catalog[i])) ++j;
            if (j < s_vector_count) continue;
            vector_entry_t* entry = &s_vectors[s_vector_count++];
            strcpy(entry->name, s_catalog[i]);
            entry->id = vector_id(entry->name);
            entry->installed = false;
        }
    }
    if (s_vector_count) qsort(s_vectors, s_vector_count, sizeof(*s_vectors), vector_order);
}

static const char* typeface_name(void) {
    return s_typeface >= FACE_COUNT ? s_vector_name : s_faces[s_typeface];
}

static void select_typeface(void) {
    mos_reader_set_viewport(R_VIEW_W, R_VIEW_H);
    if (s_typeface >= FACE_COUNT) {
        mos_reader_set_vector_font(s_vector_name);
        return;
    }
    if (s_typeface >= 2) {
        mos_reader_set_noto(s_typeface == 2);
        return;
    }
    if (!s_typeface && mos_reader_init()) {
        mos_reader_set_typeface(NULL);
        return;
    }
    s_typeface = 1;
    s_reading_font = *mos_font_for_size(s_font_size);
    s_reading_font.fallback = mos_reader_font(s_font_size <= 25 ? 25 : 30);
    const lv_font_t* fallback = s_reading_font.fallback;
    if (fallback) {
        int ascent = s_reading_font.line_height - s_reading_font.base_line;
        int descent = s_reading_font.base_line;
        int fallback_ascent = fallback->line_height - fallback->base_line;
        if (ascent < fallback_ascent) ascent = fallback_ascent;
        if (descent < fallback->base_line) descent = fallback->base_line;
        s_reading_font.line_height = ascent + descent;
        s_reading_font.base_line = descent;
    }
    mos_reader_set_typeface(&s_reading_font);
}
static char s_path[512];
static bool s_reading;

/* Weak service-owned audio session hook (P1-03a). */
extern mos_result_t mos_audio_session_get(mos_audio_session_t* out, uint32_t out_size)
    __attribute__((weak));

/* Read-along Follow state (M5b). */
static bool s_follow = false;
static char s_follow_audio_path[512] = "";
static uint32_t s_follow_audio_rev = 0;
static bool s_follow_have_rev = false;
static lv_timer_t* s_follow_timer = NULL;
static lv_timer_t* s_layout_timer = NULL;
/* The chapter map is ~67 KiB. Keep it out of the internal RAM used by
 * RTOS locks, DMA and the audio service, especially during boot. */
static shell_follow_state_t* s_follow_state;
static void follow_reset(void);
static void follow_evaluate(void);

/* P2-04a vocabulary selection/popup state. All LVGL pointers are owned by
 * their object tree and cleared before the parent page is cleaned; dictionary
 * snapshots are copied and freed immediately, never retained. */
typedef struct {
    bool active;
    mos_reader_selection_t selection;
    char definition[MOS_INTENT_DEFINITION_MAX + 1];
    char pos[MOS_DICTIONARY_MAX_POS_BYTES + 1];
    char source[96];
    char status[128];
    bool can_flashcard;
} vocab_selection_t;
static vocab_selection_t s_selection;
static vocab_selection_t s_return_selection;
static int s_hl_chapter[HL_MAX];
static int s_hl_page[HL_MAX];
static char s_hl_quote[HL_MAX][96];
static int s_hl_count = 0;
static lv_obj_t* s_hl_view = NULL;
#define HL_OVERLAYS_MAX 48
static lv_obj_t* s_hl_overlays[HL_OVERLAYS_MAX];
static int s_hl_overlay_count = 0;
/* A tap exposes handles without a lookup. A hold opens actions. The
 * first long press can still drag a passage before releasing. */
static bool s_tentative;
static bool s_hold_actions;
static int s_press_x, s_press_y;
static bool s_drag_phrase = false; /* finger still down after the long press */
static mos_reader_passage_t s_passage;
static bool s_passage_valid;
static bool s_sel_multi; /* more than one word selected */
static mos_reader_text_pos_t s_sel_anchor, s_sel_focus;
static int s_sel_handle; /* backdrop drag: 0 none, 1 start handle, 2 end handle */
static bool s_sel_handle_used;
static int s_handle_x[2], s_handle_y[2]; /* handle centres, page px */
static bool s_return_has_selection;
static bool s_return_quote_pending;
static bool s_long_press_consumed;
static lv_obj_t* s_sel_layer;
static lv_obj_t* s_sel_card;
#define SEL_MARKS_MAX (MOS_READER_PASSAGE_MAX_LINES + 4)
static lv_obj_t* s_sel_rects[SEL_MARKS_MAX];
static int s_sel_rect_count;

/* Explicit intent return state: no LVGL pointers, survives reader_close() and
 * app-root cleanup while a handler app is in front. s_return_pending tells the
 * next mos_shell_reader_open() to reopen this exact book/page. */
static bool s_return_valid;
static bool s_return_pending;
static char s_return_path[512];
static int s_return_chapter = -1;
static int s_return_page = -1;
/* Native open-book intent request (validated public user/ path resolved to an
 * absolute card path by the shell before navigation). */
static bool s_req_open_pending;
static char s_req_open_path[512];
static int s_req_open_chapter = -1;
static char s_req_open_quote[MOS_READER_SEEK_QUOTE_MAX + 1];

static const lv_font_t* reader_font(int size, const lv_font_t* fallback) {
    const lv_font_t* f = mos_reader_font(size);
    return f ? f : fallback;
}

static lv_obj_t* reader_button(lv_obj_t* parent, const char* text, int x, int y, int w, int h,
                               void (*cb)(lv_event_t*), int op) {
    lv_obj_t* b = mos_obj(parent);
    mos_card_style(b, 6, 1);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_center(mos_label(b, text, mos_font_body()));
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void*)(intptr_t)op);
    return b;
}

static void library_show(void);
static void library_scan(void);

static bool s_picker_visible;
static void close_menu_now(void) {
    s_picker_visible = false;
    s_field = NULL;
    if (s_menu) {
        lv_obj_delete(s_menu);
        s_menu = NULL;
    }
}

static void selection_delete_marks(void) {
    for (int i = 0; i < s_sel_rect_count && i < SEL_MARKS_MAX; ++i) {
        if (s_sel_rects[i]) {
            lv_obj_delete(s_sel_rects[i]);
            s_sel_rects[i] = NULL;
        }
    }
    s_sel_rect_count = 0;
}

static void selection_delete_ui(void) {
    if (s_sel_layer) {
        lv_obj_delete(s_sel_layer);
        s_sel_layer = NULL;
        s_sel_card = NULL;
    }
    selection_delete_marks();
}

/* The selected text: the whole passage, or the single (dictionary) word. */
static const char* selection_text(void) {
    return s_passage_valid && s_passage.text[0] ? s_passage.text : s_selection.selection.word;
}

/* The boxes of the selection on the page: one per passage line, or the
 * word's own rects. */
static int selection_rects(const mos_reader_selection_rect_t** out) {
    if (s_passage_valid) {
        *out = s_passage.lines;
        return s_passage.line_count;
    }
    *out = s_selection.selection.rects;
    return s_selection.selection.rect_count;
}

static void selection_mark(int x, int y, int w, int h, bool invert) {
    if (s_sel_rect_count >= SEL_MARKS_MAX || !s_layer) return;
    lv_obj_t* box = mos_obj(s_layer);
    lv_obj_set_pos(box, R_VIEW_X + x, R_VIEW_Y + y);
    lv_obj_set_size(box, w, h);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    if (invert) {
        /* White with a difference blend turns black text on white paper into
         * white text on black, like a selected word in a phone reader. */
        lv_obj_set_style_bg_color(box, lv_color_white(), 0);
        lv_obj_set_style_blend_mode(box, LV_BLEND_MODE_DIFFERENCE, 0);
    } else {
        lv_obj_set_style_bg_color(box, lv_color_black(), 0);
    }
    s_sel_rects[s_sel_rect_count++] = box;
}

/* Inverted selection boxes plus, for a passage, a handle under each end. */
static void selection_draw_marks(void) {
    selection_delete_marks();
    const mos_reader_selection_rect_t* rects = NULL;
    const int n = selection_rects(&rects);
    for (int i = 0; i < n; ++i) {
        if (rects[i].w <= 0 || rects[i].h <= 0) continue;
        selection_mark(rects[i].x - 2, rects[i].y, rects[i].w + 4, rects[i].h, true);
    }
    if (!s_passage_valid || n == 0) return;
    const mos_reader_selection_rect_t* a = &rects[0];
    const mos_reader_selection_rect_t* b = &rects[n - 1];
    s_handle_x[0] = a->x;
    s_handle_y[0] = a->y + a->h + 12;
    s_handle_x[1] = b->x + b->w;
    s_handle_y[1] = b->y + b->h + 12;
    if (!s_drag_phrase) {
        for (int h = 0; h < 2; ++h) {
            selection_mark(s_handle_x[h] - 2, s_handle_y[h] - 12, 4, 10, false);
            selection_mark(s_handle_x[h] - 11, s_handle_y[h] - 2, 22, 22, false);
        }
    }
}

static void selection_clear(bool clear_quote) {
    const bool had = s_selection.active;
    selection_delete_ui();
    s_drag_phrase = false;
    s_passage_valid = false;
    s_tentative = s_hold_actions = false;
    s_sel_multi = false;
    s_sel_handle = 0;
    memset(&s_selection, 0, sizeof(s_selection));
    if (clear_quote && had) mos_reading_context_set_quote(NULL);
}

static void vocab_make_flashcard(void);
static void vocab_save_quote(void);

static void vocab_finalize_popup(void);

static bool event_page_point(int* x, int* y) {
    lv_indev_t* indev = lv_indev_active();
    if (!indev || !s_layer) return false;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t area;
    lv_obj_get_coords(s_layer, &area);
    *x = (int)p.x - (int)area.x1 - R_VIEW_X;
    *y = (int)p.y - (int)area.y1 - R_VIEW_Y;
    return true;
}

static void finalize_async_cb(void* arg) {
    (void)arg;
    if (!s_selection.active || s_menu || !s_layer) return;
    vocab_finalize_popup();
}

static bool select_word(int x, int y, bool tentative);

static void retarget_selection(int x, int y) {
    // Keep the transparent layer and Resume button when only the marks move.
    if (!s_tentative) selection_clear(true);
    if (!select_word(x, y, true)) selection_clear(true);
}

static void popup_backdrop_cb(lv_event_t* e) {
    const lv_event_code_t code = lv_event_get_code(e);
    int x = 0, y = 0;
    if (code == LV_EVENT_PRESSED) {
        s_sel_handle = 0;
        s_sel_handle_used = s_hold_actions = false;
        if (!s_passage_valid || !event_page_point(&x, &y)) return;
        s_press_x = x;
        s_press_y = y;
        const int d0 = LV_ABS(x - s_handle_x[0]) + LV_ABS(y - s_handle_y[0]);
        const int d1 = LV_ABS(x - s_handle_x[1]) + LV_ABS(y - s_handle_y[1]);
        for (int i = 0; i < 2; ++i) {
            const int h = (d1 < d0) ? 1 - i : i;
            if (LV_ABS(x - s_handle_x[h]) <= 48 && LV_ABS(y - s_handle_y[h]) <= 56) {
                s_sel_handle = h + 1;
                s_sel_anchor = s_passage.from;
                s_sel_focus = s_passage.to;
                break;
            }
        }
        return;
    }
    if (code == LV_EVENT_LONG_PRESSED && s_tentative && !s_sel_handle_used) {
        s_hold_actions = true;
        return;
    }
    if (code == LV_EVENT_PRESSING) {
        if (!s_sel_handle || s_hold_actions || !event_page_point(&x, &y)) return;
        // A short word can be entirely within a handle's hit area.
        // Don't move the selection until the finger actually drags.
        if (!s_sel_handle_used && LV_ABS(x-s_press_x) < 12 && LV_ABS(y-s_press_y) < 12) return;
        if (!s_sel_handle_used && s_sel_card) lv_obj_add_flag(s_sel_card, LV_OBJ_FLAG_HIDDEN);
        s_sel_handle_used = true;
        /* The finger is on the handle, under the line: aim at the text above. */
        mos_reader_text_pos_t pos;
        if (!mos_reader_word_pos_at(x, y - 40, true, &pos)) return;
        mos_reader_text_pos_t* end = s_sel_handle == 1 ? &s_sel_anchor : &s_sel_focus;
        if (pos.line == end->line && pos.start == end->start) return;
        *end = pos;
        static mos_reader_passage_t next;
        if (mos_reader_passage(s_sel_anchor, s_sel_focus, &next)) {
            s_passage = next;
            selection_draw_marks();
        }
        return;
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_sel_handle = 0;
        // A tap within a handle hit box still belongs to the word under it.
        if (!s_sel_handle_used && !s_hold_actions) return;
        s_sel_handle_used = true;
        if (code == LV_EVENT_RELEASED && s_hold_actions) s_tentative = false;
        s_hold_actions = false;
        if (s_tentative) {
            selection_draw_marks();
        } else {
            // Rebuilding deletes this backdrop. Wait until dispatch returns.
            lv_async_call(finalize_async_cb, NULL);
        }
        return;
    }
    if (code != LV_EVENT_CLICKED || s_sel_handle_used) return;
    if (event_page_point(&x, &y)) retarget_selection(x, y);
    else selection_clear(true);
}

static void popup_card_cb(lv_event_t* e) { (void)e; }

static void vocab_highlight(bool annotate);
static void vocab_remove_highlight(void);
static void highlights_render_page(void);

static void open_web_async_cb(void* arg) {
    (void)arg;
    mos_shell_open_app("web");
}

static void popup_action_cb(lv_event_t* e) {
    const int op = (int)(intptr_t)lv_event_get_user_data(e);
    if (op == 0) {
        selection_clear(true);
    } else if (op == 1) {
        vocab_make_flashcard();
    } else if (op == 2) {
        vocab_save_quote();
    } else if (op == 3) {
        vocab_highlight(false);
    } else if (op == 4) {
        vocab_highlight(true);
    } else if (op == 5) {
        vocab_remove_highlight();
    } else if (op == 6) {
        /* Search the selection on the web. Opening Web replaces this screen,
         * so it runs after this button's event, not inside it. */
        mos_reader_save_progress();
        mos_shell_web_search(selection_text());
        lv_async_call(open_web_async_cb, NULL);
    }
}

static void selection_build_ui(void) {
    if (!s_layer || !s_selection.active) return;
    selection_delete_ui();
    const mos_reader_selection_t* sel = &s_selection.selection;
    selection_draw_marks();

    s_sel_layer = mos_obj(s_layer);
    lv_obj_set_pos(s_sel_layer, 0, 0);
    lv_obj_set_size(s_sel_layer, 684, 1172);
    lv_obj_add_flag(s_sel_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_sel_layer, popup_backdrop_cb, LV_EVENT_ALL, NULL);

    mos_invert(reader_button(s_sel_layer, "Resume", 12, 1088, 660, 80, popup_action_cb, 0), true);
    if (s_tentative) return;
    lv_obj_t* card = mos_obj(s_sel_layer);
    s_sel_card = card;
    {
        /* Card at the top or bottom, whichever is away from the selection. */
        const mos_reader_selection_rect_t* rects = NULL;
        const int n = selection_rects(&rects);
        int mid = 586;
        if (n > 0) mid = R_VIEW_Y + (rects[0].y + rects[n - 1].y + rects[n - 1].h) / 2;
        lv_obj_set_pos(card, 24, mid > 548 ? 12 : 1076 - (s_sel_multi ? 462 : 676));
    }
    lv_obj_set_size(card, 636, s_sel_multi ? 462 : 676);
    mos_card_style(card, 10, 2);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, popup_card_cb, LV_EVENT_CLICKED, NULL);

    char word_line[MOS_READER_SELECTION_WORD_MAX + 8];
    if (s_sel_multi) {
        snprintf(word_line, sizeof(word_line), "Selected passage");
    } else {
        snprintf(word_line, sizeof(word_line), "%s%s", sel->word,
                 (sel->truncated || sel->incomplete) ? "…" : "");
    }
    lv_obj_t* word = mos_label(card, word_line, reader_font(30, mos_font_title()));
    lv_obj_set_pos(word, 24, 20);
    lv_obj_set_size(word, 588, 48);
    lv_label_set_long_mode(word, LV_LABEL_LONG_MODE_DOTS);

    char meta[192] = {0};
    if (s_selection.pos[0] && s_selection.source[0]) {
        snprintf(meta, sizeof(meta), "%s  ·  %s", s_selection.pos, s_selection.source);
    } else if (s_selection.pos[0]) {
        snprintf(meta, sizeof(meta), "%s", s_selection.pos);
    } else if (s_selection.source[0]) {
        snprintf(meta, sizeof(meta), "%s", s_selection.source);
    }
    if (meta[0]) {
        lv_obj_t* m = mos_label(card, meta, mos_font_caption());
        lv_obj_set_pos(m, 24, 70);
        lv_obj_set_size(m, 588, 40);
        lv_label_set_long_mode(m, LV_LABEL_LONG_MODE_DOTS);
    }

    static char body[MOS_INTENT_DEFINITION_MAX + 220];
    body[0] = '\0';
    if (s_selection.definition[0]) {
        snprintf(body, sizeof(body), "%s", s_selection.definition);
        if (s_selection.status[0]) {
            size_t n = strlen(body);
            snprintf(body + n, sizeof(body) - n, "\n\n%s", s_selection.status);
        }
    } else if (s_selection.status[0]) {
        snprintf(body, sizeof(body), "%s", s_selection.status);
    } else {
        snprintf(body, sizeof(body), "No definition available.");
    }
    lv_obj_t* def = mos_label(card, body, mos_font_body());
    lv_obj_set_pos(def, 24, 116);
    lv_obj_set_size(def, 588, s_sel_multi ? 100 : 310);
    lv_label_set_long_mode(def, LV_LABEL_LONG_MODE_DOTS);

    const int y = s_sel_multi ? 230 : 444;
    reader_button(card, "Highlight", 20, y, 290, 66, popup_action_cb, 3);
    reader_button(card, "Quick note", 322, y, 290, 66, popup_action_cb, 4);
    reader_button(card, "Save quote", 20, y+74, 290, 66, popup_action_cb, 2);
    reader_button(card, "Search web", 322, y+74, 290, 66, popup_action_cb, 6);
    if (s_selection.can_flashcard)
        reader_button(card, "Flashcard", 20, y+148, 290, 66, popup_action_cb, 1);
    reader_button(card, "Remove", s_selection.can_flashcard ? 322 : 20, y+148,
                  s_selection.can_flashcard ? 290 : 592, 66, popup_action_cb, 5);
}

static void vocab_select_at(int page_x, int page_y);

/* The finger lifted (or a handle was let go): one word gets its dictionary
 * card; a passage gets its text and the highlight/quote actions. */
static void vocab_finalize_popup(void) {
    if (!s_passage_valid) {
        if (!s_selection.active) return;
        selection_build_ui();
        return;
    }
    s_sel_anchor = s_passage.from;
    s_sel_focus = s_passage.to;
    const bool one_word = s_passage.from.line == s_passage.to.line &&
                          s_passage.from.start == s_passage.to.start;
    if (one_word && s_passage.line_count > 0) {
        const mos_reader_selection_rect_t r = s_passage.lines[0];
        vocab_select_at(r.x + r.w / 2, r.y + r.h / 2);
        return;
    }
    memset(&s_selection, 0, sizeof(s_selection));
    s_selection.active = true;
    s_sel_multi = true;
    mos_reader_selection_t* sel = &s_selection.selection;
    const size_t len = strlen(s_passage.text);
    snprintf(sel->word, sizeof(sel->word), "%.*s", (int)MOS_READER_SELECTION_WORD_MAX, s_passage.text);
    sel->truncated = len > MOS_READER_SELECTION_WORD_MAX || s_passage.truncated;
    for (uint8_t i = 0; i < s_passage.line_count && i < MOS_READER_SELECTION_MAX_RECTS; ++i) {
        sel->rects[sel->rect_count++] = s_passage.lines[i];
    }
    sel->chapter_index = s_passage.chapter_index;
    sel->page = s_passage.page;
    int words = 1;
    for (const char* c = s_passage.text; *c; ++c) {
        if (*c == ' ') ++words;
    }
    snprintf(s_selection.definition, sizeof(s_selection.definition), "%d words. Drag the handles to adjust.", words);
    snprintf(s_selection.source, sizeof(s_selection.source), "%s",
             s_passage.truncated ? "Selection shortened" : "Passage");
    s_selection.can_flashcard = false;
    mos_reading_context_set_quote(sel->word);
    selection_build_ui();
}

static bool text_has_non_ascii(const char* s) {
    if (!s) return false;
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        if (*p >= 0x80u) return true;
    }
    return false;
}

static void vocab_make_flashcard(void) {
    if (!s_selection.active || !s_selection.can_flashcard ||
        !s_selection.definition[0] || !s_selection.selection.word[0]) {
        mos_ui_toast("No definition to save");
        return;
    }
    /* Large intent/context snapshots stay off the UI task stack (single UI
     * task; no reentrancy through submit). */
    static mos_intent_t flash;
    memset(&flash, 0, sizeof(flash));
    flash.struct_size = (uint32_t)sizeof(flash);
    flash.version = MOS_INTENT_VERSION;
    flash.action = MOS_INTENT_CREATE_FLASHCARD;
    flash.chapter_index = -1;
    flash.page = -1;
    if (strlen(s_selection.selection.word) > MOS_INTENT_WORD_MAX ||
        strlen(s_selection.definition) > MOS_INTENT_DEFINITION_MAX) {
        mos_ui_toast("Draft too large to save");
        return;
    }
    snprintf(flash.word, sizeof(flash.word), "%s", s_selection.selection.word);
    snprintf(flash.definition, sizeof(flash.definition), "%s", s_selection.definition);
    snprintf(flash.deck, sizeof(flash.deck), "Vocabulary");

    static mos_reading_context_t source_ctx;
    memset(&source_ctx, 0, sizeof(source_ctx));
    source_ctx.struct_size = (uint32_t)sizeof(source_ctx);
    source_ctx.version = MOS_READING_CONTEXT_VERSION;
    if (mos_reading_context_copy(&source_ctx, sizeof(source_ctx)) == MOS_OK &&
        (source_ctx.flags & MOS_READING_CTX_ACTIVE) != 0) {
        flash.flags |= MOS_INTENT_FLAG_HAS_SOURCE;
        flash.source = source_ctx;
    }

    uint32_t req_id = 0;
    const mos_result_t rc = mos_intents_submit_native("reader", &flash,
                                                      (uint32_t)sizeof(flash), &req_id);
    if (rc != MOS_OK) {
        if (rc == MOS_ERR_BUSY) mos_ui_toast("Another request is in progress");
        else if (rc == MOS_ERR_UNSUPPORTED) mos_ui_toast("Flashcard intents are unavailable");
        else mos_ui_toast("Could not create flashcard draft");
        return;
    }
    ESP_LOGI(R_TAG, "flashcard draft queued word=%s request=%u",
             s_selection.selection.word, (unsigned)req_id);
}

static void vocab_save_quote(void) {
    if (!s_selection.active || !selection_text()[0]) {
        mos_ui_toast("No selection to save");
        return;
    }
    /* Publish the selected bounded quote through the reading-context API so
     * the source snapshot carries it (and any truncation) honestly. */
    mos_reading_context_set_quote(s_selection.selection.word);

    mos_local_time_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_LOCAL_TIME_SNAPSHOT_VERSION;
    char date[MOS_INTENT_DATE_MAX + 1];
    date[0] = '\0';
    if (mos_svc_time_snapshot(&snap, (uint32_t)sizeof(snap)) != MOS_OK || !snap.valid) {
        mos_ui_toast("Save quote unavailable: INVALID (no clock)");
        return;
    }
    snprintf(date, sizeof(date), "%04d-%02d-%02d", (int)snap.year, (int)snap.month,
             (int)snap.day);

    /* The native shell cannot query the app-ABI MOS_CAP_INTENT_NOTE_HANDOFF
     * capability (it has no app api table). It therefore attempts the public
     * submit and maps MOS_ERR_UNSUPPORTED to UNAVAILABLE; that is the honest
     * capability gate for an old/missing Notes. */
    if (!mos_intents_ready()) {
        mos_ui_toast("Save quote unavailable: UNAVAILABLE");
        return;
    }

    static mos_intent_t edit;
    memset(&edit, 0, sizeof(edit));
    edit.struct_size = (uint32_t)sizeof(edit);
    edit.version = MOS_INTENT_VERSION;
    edit.action = MOS_INTENT_EDIT_DAILY_NOTE;
    edit.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN | MOS_INTENT_FLAG_HAS_SOURCE;
    edit.chapter_index = -1;
    edit.page = -1;
    snprintf(edit.date, sizeof(edit.date), "%s", date);
    snprintf(edit.quote, sizeof(edit.quote), "%.*s", (int)sizeof(edit.quote) - 1, selection_text());

    static mos_reading_context_t source_ctx;
    memset(&source_ctx, 0, sizeof(source_ctx));
    source_ctx.struct_size = (uint32_t)sizeof(source_ctx);
    source_ctx.version = MOS_READING_CONTEXT_VERSION;
    if (mos_reading_context_copy(&source_ctx, sizeof(source_ctx)) == MOS_OK &&
        (source_ctx.flags & MOS_READING_CTX_ACTIVE) != 0) {
        edit.source = source_ctx;
        edit.flags |= MOS_INTENT_FLAG_HAS_SOURCE;
    } else {
        edit.flags &= ~MOS_INTENT_FLAG_HAS_SOURCE;
    }

    s_return_quote_pending = true;
    uint32_t req_id = 0;
    const mos_result_t rc = mos_intents_submit_app("reader", MOS_PERM_USER_WRITE, &edit,
                                                  (uint32_t)sizeof(edit), &req_id);
    if (rc == MOS_OK) {
        ESP_LOGI(R_TAG, "quote capture queued date=%s request=%u", date, (unsigned)req_id);
        return;
    }
    s_return_quote_pending = false;
    if (rc == MOS_ERR_BUSY) {
        mos_ui_toast("Save quote unavailable: BUSY");
    } else if (rc == MOS_ERR_DENIED) {
        mos_ui_toast("Save quote unavailable: DENIED");
    } else if (rc == MOS_ERR_INVALID) {
        mos_ui_toast("Save quote unavailable: INVALID");
    } else if (rc == MOS_ERR_UNSUPPORTED) {
        mos_ui_toast("Save quote unavailable: UNAVAILABLE");
    } else {
        mos_ui_toast("Could not save quote");
    }
}

static void book_folder(char folder[128]) {
    const char* title = mos_reader_title();
    size_t n = 0;
    const char* p = title ? title : "";
    for (; *p && n < 127; ++p) {
        if ((unsigned char)*p < 32) continue;
        folder[n++] = strchr("/\\:*?\"<>|", *p) ? '_' : *p;
    }
    if (((unsigned char)*p & 0xc0) == 0x80) {
        while (n && ((unsigned char)folder[n-1] & 0xc0) == 0x80) --n;
        if (n) --n;
    }
    while (n && (folder[n-1] == '.' || folder[n-1] == ' ')) --n;
    folder[n] = 0;
    if (!n) strcpy(folder, "book");
}

static bool save_note(const char* body, char* relative, size_t capacity) {
    char folder[128], dir[180], file[256];
    book_folder(folder);
    snprintf(dir, sizeof(dir), "/sdcard/user/notes/%s", folder);
    mkdir("/sdcard/user", 0777);
    mkdir("/sdcard/user/notes", 0777);
    mkdir(dir, 0777);
    int chapter = mos_reader_chapter_index() + 1;
    int page = mos_reader_current_page();
    int fd = -1;
    for (int i = 0; i < 4; ++i) {
        int len = snprintf(relative, capacity, "user/notes/%s/Ch%d-%08lx.md",
                           folder, chapter, (unsigned long)esp_random());
        if (len < 0 || (size_t)len >= capacity) return false;
        snprintf(file, sizeof(file), "/sdcard/%s", relative);
        fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0666);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return false;
    FILE* f = fdopen(fd, "w");
    if (!f) { close(fd); return false; }
    fprintf(f, "# %s\n\nChapter %d", mos_reader_title(), chapter);
    if (page > 0) fprintf(f, ", page %d", page);
    fprintf(f, "\n\n");
    if (s_selection.active) fprintf(f, "> %s\n\n", selection_text());
    fprintf(f, "%s\n", body);
    bool ok = !ferror(f);
    return fclose(f) == 0 && ok;
}

static void editor_action(lv_event_t* e) {
    int op = (int)(intptr_t)lv_event_get_user_data(e);
    if (!s_field) return;
    const char* body = lv_textarea_get_text(s_field);
    char path[MOS_INTENT_PATH_MAX + 1];
    if (op && !s_reading) {
        if (strlen(body) >= sizeof(s_query)) { mos_ui_toast("Shorten the search"); return; }
        strcpy(s_query, body);
        library_scan();
        library_show();
        return;
    }
    if (op) {
        if (op == 1 && !body[strspn(body, " \n\t\r")]) { mos_ui_toast("Write a note first"); return; }
        if (!save_note(body, path, sizeof(path))) { mos_ui_toast("Could not save. Check SD card"); return; }
    }
    close_menu_now();
    if (op) {
        if (s_selection.active) vocab_highlight(false);
        if (op == 2) {
            static mos_intent_t edit;
            memset(&edit, 0, sizeof(edit));
            edit.struct_size = sizeof(edit);
            edit.version = MOS_INTENT_VERSION;
            edit.action = MOS_INTENT_EDIT_NOTE;
            edit.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
            strcpy(edit.path, path);
            mos_reader_save_progress();
            uint32_t id = 0;
            if (mos_intents_submit_app("reader", MOS_PERM_USER_WRITE, &edit, sizeof(edit), &id) != MOS_OK)
                mos_ui_toast("Saved. Open it in Notes or Vault");
        } else mos_ui_toast("Saved in Notes and Vault");
    }
    mos_display_request_transition();
}

static void editor_show(bool search) {
    close_menu_now();
    s_menu = mos_obj(s_page);
    mos_card_style(s_menu, 0, 0);
    lv_obj_set_size(s_menu, 684, 1172);
    lv_obj_add_flag(s_menu, LV_OBJ_FLAG_CLICKABLE);
    const char* title = search ? "Find a book" : s_selection.active ? "Quick note" : "New book note";
    lv_obj_set_pos(mos_label(s_menu, title, mos_font_title()), 32, 28);
    lv_obj_t* context = mos_label(s_menu, search ? "Search by title or filename" :
                                 s_selection.active ? selection_text() : mos_reader_title(), mos_font_body());
    lv_obj_set_pos(context, 32, 110);
    lv_obj_set_size(context, 620, 128);
    lv_label_set_long_mode(context, LV_LABEL_LONG_MODE_DOTS);
    s_field = lv_textarea_create(s_menu);
    lv_textarea_set_one_line(s_field, search);
    lv_textarea_set_max_length(s_field, search ? 80 : 800);
    lv_obj_set_style_text_font(s_field, mos_font_body(), 0);
    lv_obj_set_pos(s_field, 32, 248);
    lv_obj_set_size(s_field, 620, search ? 72 : 280);
    lv_textarea_set_text(s_field, search ? s_query : "");
    lv_textarea_set_placeholder_text(s_field, search ? "Book title" : "Your thoughts...");
    reader_button(s_menu, "Cancel", 32, 560, 164, 80, editor_action, 0);
    if (!search) reader_button(s_menu, "Edit in Notes", 208, 560, 248, 80, editor_action, 2);
    reader_button(s_menu, search ? "Find" : "Save", 468, 560, 184, 80, editor_action, 1);
    lv_obj_t* kb = mos_keyboard_create(s_menu);
    lv_obj_set_size(kb, 684, mos_keyboard_height(1172));
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(kb, s_field);
    lv_obj_add_event_cb(kb, editor_action, LV_EVENT_READY, (void*)(intptr_t)1);
    mos_display_request_transition();
}

static void vocab_highlight(bool annotate) {
    if (!s_selection.active || !selection_text()[0]) return;
    if (annotate) { editor_show(false); return; }
    char folder[128];
    book_folder(folder);
    char dirpath[320];
    snprintf(dirpath, sizeof(dirpath), "/sdcard/user/notes/%s", folder);
    mkdir("/sdcard/user", 0777);
    mkdir("/sdcard/user/notes", 0777);
    mkdir(dirpath, 0777);

    char filepath[512];
    snprintf(filepath, sizeof(filepath), "%s/highlights.md", dirpath);

    /* Append a highlight entry. */
    FILE* f = fopen(filepath, "a");
    if (!f) {
        mos_ui_toast("Could not save highlight");
        return;
    }
    int ch = mos_reader_chapter_index();
    /* Page numbers exist only once the book is laid out (-1 before); a
     * highlight saved earlier keeps its text but is not drawn on a page. */
    int pg = mos_reader_current_page();
    fprintf(f, "\n## Chapter %d, page %d\n\n> %s\n\n",
            ch >= 0 ? ch + 1 : 0, pg > 0 ? pg : 0, selection_text());
    /* Store page-local rects so the highlight can be re-rendered on reopen. */
    if (pg > 0) {
        fprintf(f, "layout: %d %d %d\n", s_font_size, s_typeface, s_margin);
        fprintf(f, "rects:");
        const mos_reader_selection_rect_t* rects = NULL;
        const int n = selection_rects(&rects);
        for (int r = 0; r < n; ++r) {
            fprintf(f, " %d,%d,%d,%d;", (int)rects[r].x, (int)rects[r].y, (int)rects[r].w,
                    (int)rects[r].h);
        }
        fprintf(f, "\n");
    }
    bool ok = !ferror(f);
    if (fclose(f) || !ok) { mos_ui_toast("Could not save highlight"); return; }
    mos_ui_toast("Highlighted");
    highlights_render_page();
    selection_clear(true);
}

static void vocab_remove_highlight(void) {
    if (!s_selection.active || !s_selection.selection.word[0]) {
        mos_ui_toast("No selection");
        return;
    }
    char folder[128];
    book_folder(folder);
    char filepath[512], tmppath[512];
    snprintf(filepath, sizeof(filepath), "/sdcard/user/notes/%s/highlights.md", folder);
    snprintf(tmppath, sizeof(tmppath), "/sdcard/user/notes/%s/highlights.tmp", folder);
    /* Highlight files are small: read the whole file on the heap (the UI
     * task stack is only 16 KB), then write back every block except the one
     * on this page whose quote matches or whose rects overlap the selection. */
    FILE* in = fopen(filepath, "rb");
    if (!in) { mos_ui_toast("No highlights file"); return; }
    fseek(in, 0, SEEK_END);
    long len = ftell(in);
    fseek(in, 0, SEEK_SET);
    char* buf = (len > 0 && len < 256 * 1024) ? malloc((size_t)len + 1) : NULL;
    if (!buf || fread(buf, 1, (size_t)len, in) != (size_t)len) {
        fclose(in);
        free(buf);
        mos_ui_toast("Could not remove");
        return;
    }
    fclose(in);
    buf[len] = '\0';
    const int cur_ch = mos_reader_chapter_index() + 1;
    const int cur_pg = mos_reader_current_page();
    FILE* out = fopen(tmppath, "wb");
    if (!out) { free(buf); mos_ui_toast("Could not remove"); return; }
    bool removed = false, wrote = true;
    char* p = strstr(buf, "## Chapter");
    if (!p) p = buf + len;
    if (p != buf) wrote = fwrite(buf, 1, p-buf, out) == (size_t)(p-buf);
    while (*p) {
        /* A block runs from its "## Chapter" line up to the next one; text
         * before the first block is kept as is. */
        char* next = strstr(p + 1, "\n## Chapter");
        char* end = next ? next + 1 : buf + len;
        bool hit = false;
        int ch = 0, pg = 0;
        if (!removed && !strncmp(p, "## Chapter", 10) &&
            sscanf(p, "## Chapter %d, page %d", &ch, &pg) == 2 && ch == cur_ch && (pg == cur_pg || pg == 0)) {
            const char* q = strstr(p, "\n> ");
            const char* text = selection_text();
            const size_t wl = strlen(text);
            if (q && q < end && wl && !strncmp(q + 3, text, wl) &&
                (q[3 + wl] == '\n' || q[3 + wl] == '\r')) {
                hit = true;
            }
            const char* r = strstr(p, "\nrects:");
            r = (r && r < end) ? r + 7 : NULL;
            const char* layout = strstr(p, "\nlayout: ");
            if (layout && layout < end) {
                int size, face, margin;
                if (sscanf(layout, "\nlayout: %d %d %d", &size, &face, &margin) != 3 ||
                    size != s_font_size || face != s_typeface || margin != s_margin) r = NULL;
            } else if (s_font_size != 30 || s_typeface || s_margin != 24) r = NULL;
            while (r && !hit && r < end && *r != '\n') {
                int x, y, w, h, used = 0;
                if (sscanf(r, " %d,%d,%d,%d;%n", &x, &y, &w, &h, &used) != 4 || used == 0) break;
                r += used;
                const mos_reader_selection_rect_t* rects = NULL;
                const int nr = selection_rects(&rects);
                for (int i = 0; i < nr; ++i) {
                    const int sx = rects[i].x;
                    const int sy = rects[i].y;
                    const int sw = rects[i].w;
                    const int sh = rects[i].h;
                    if (sx < x + w && x < sx + sw && sy < y + h && y < sy + sh) { hit = true; break; }
                }
            }
        }
        if (hit) removed = true;
        else if (fwrite(p, 1, end-p, out) != (size_t)(end-p)) wrote = false;
        p = end;
    }
    free(buf);
    if (fclose(out) != 0 || !wrote || !removed) {
        remove(tmppath);
        mos_ui_toast(removed ? "Could not remove" : "No highlight here");
        return;
    }
    // FAT rename cannot replace a live file. Keep the original until the
    // replacement succeeds and preserve the backup if rollback fails.
    char backup[256];
    snprintf(backup, sizeof(backup), "/sdcard/user/notes/%s/highlights.bak", folder);
    if (access(backup, F_OK) == 0 || rename(filepath, backup) != 0) {
        mos_ui_toast("Could not back up highlights");
        return;
    }
    if (rename(tmppath, filepath) != 0) {
        if (rename(backup, filepath) != 0) mos_ui_toast("Restore highlights.bak in Notes");
        else mos_ui_toast("Could not remove");
        return;
    }
    remove(backup);
    selection_clear(true);
    mos_ui_toast("Highlight removed");
    /* Re-render page. */
    highlights_render_page();
    mos_display_request_transition();
}

static void vocab_select_at(int page_x, int page_y) {
    if (!s_reading || !s_image || s_menu) return;
    mos_reader_selection_t snap;
    if (!mos_reader_select_word_at(page_x, page_y, &snap)) {
        if (s_selection.active) {
            selection_clear(true);
        }
        return;
    }
    bool handles = s_passage_valid;
    selection_clear(false);
    s_passage_valid = handles;
    s_selection.active = true;
    s_selection.selection = snap;
    if (snap.incomplete || snap.truncated) {
        /* Never look up or flashcard a partial word reconstructed across a
         * page/limit boundary; show an explicit bounded status instead. */
        snprintf(s_selection.status, sizeof(s_selection.status), "%s",
                 snap.incomplete
                     ? "Word is incomplete on this page (may continue across a page boundary)."
                     : "Selected word is too long to look up exactly.");
        s_selection.can_flashcard = false;
        mos_reading_context_set_quote(NULL);
        selection_build_ui();
        ESP_LOGI(R_TAG, "vocab select incomplete word=%s truncated=%d incomplete=%d",
                 snap.word, snap.truncated ? 1 : 0, snap.incomplete ? 1 : 0);
        return;
    }
    mos_reading_context_set_quote(snap.word);

    mos_dictionary_result_t* res = NULL;
    const mos_dictionary_status_t st = mos_dictionary_lookup(snap.word, &res);
    if (st == MOS_DICTIONARY_OK && res) {
        if (res->meaning_count > 0) {
            const mos_dictionary_meaning_t* m = &res->meanings[0];
            snprintf(s_selection.pos, sizeof(s_selection.pos), "%s", m->part_of_speech);
            if (m->definition_count > 0) {
                snprintf(s_selection.definition, sizeof(s_selection.definition), "%s",
                         m->definitions[0].text);
                if (m->definitions[0].text_truncated) {
                    snprintf(s_selection.status, sizeof(s_selection.status),
                             "Definition truncated by local dictionary.");
                }
            }
            const char* layer = res->layer == MOS_DICTIONARY_LAYER_SHARED ? "Shared dictionary"
                              : res->layer == MOS_DICTIONARY_LAYER_SEED ? "Built-in dictionary"
                              : "Local dictionary";
            const char* format = res->source == 1 ? "WordNet 3.1"
                               : res->source == 2 ? "Wiktionary" : "local data";
            snprintf(s_selection.source, sizeof(s_selection.source), "%s (%s)", layer, format);
        }
        if (s_selection.definition[0] == '\0') {
            snprintf(s_selection.status, sizeof(s_selection.status),
                     "Definition unavailable (empty result).");
        } else {
            s_selection.can_flashcard = true;
            if (res->truncated && s_selection.status[0] == '\0') {
                snprintf(s_selection.status, sizeof(s_selection.status),
                         "Dictionary result was truncated.");
            }
        }
    } else if (st == MOS_DICTIONARY_NOT_FOUND) {
        snprintf(s_selection.status, sizeof(s_selection.status), "No local definition found.");
    } else if (st == MOS_DICTIONARY_UNSUPPORTED) {
        snprintf(s_selection.status, sizeof(s_selection.status),
                 "Local dictionary does not support this word.");
    } else if (st == MOS_DICTIONARY_MISSING) {
        snprintf(s_selection.status, sizeof(s_selection.status), "Local dictionary is unavailable.");
    } else if (st == MOS_DICTIONARY_CORRUPT) {
        snprintf(s_selection.status, sizeof(s_selection.status),
                 "Local dictionary data is damaged.");
    } else if (st == MOS_DICTIONARY_RESOURCE) {
        snprintf(s_selection.status, sizeof(s_selection.status),
                 "Dictionary lookup ran out of memory.");
    } else if (st == MOS_DICTIONARY_ERROR) {
        snprintf(s_selection.status, sizeof(s_selection.status), "Dictionary lookup failed.");
    } else if (st == MOS_DICTIONARY_INVALID_ARGUMENT) {
        snprintf(s_selection.status, sizeof(s_selection.status), "%s",
                 text_has_non_ascii(snap.word)
                     ? "Non-ASCII word: local definition is not supported."
                     : "This word cannot be looked up locally.");
    } else {
        snprintf(s_selection.status, sizeof(s_selection.status), "Dictionary lookup failed.");
    }
    if (res) mos_dictionary_result_free(res);
    selection_build_ui();
    ESP_LOGI(R_TAG, "vocab select word=%s status=%d flashcard=%d rects=%u", snap.word,
             (int)st, s_selection.can_flashcard ? 1 : 0, (unsigned)snap.rect_count);
}

static void refresh_footer(void) {
    if (!s_footer) return;
    char line[320];
    const char* title = mos_reader_title();
    const char* chapter = "";
    if (s_reading && mos_reader_is_open()) chapter = mos_reader_chapter_title();
    const int pct_x10 = mos_reader_progress_x10();
    if (pct_x10 >= 0) {
        snprintf(line, sizeof(line), "%s%s%s  %d%%", title ? title : "", chapter[0] ? " · " : "",
                 chapter, pct_x10 / 10);
    } else {
        snprintf(line, sizeof(line), "%s", title ? title : "");
    }
    lv_label_set_text(s_footer, line);
}

static void highlights_render_page(void) {
    /* Clean previous overlays. */
    for (int i = 0; i < s_hl_overlay_count; ++i) {
        if (s_hl_overlays[i]) { lv_obj_delete(s_hl_overlays[i]); s_hl_overlays[i] = NULL; }
    }
    s_hl_overlay_count = 0;
    if (!s_reading || !s_layer) return;
    /* Read highlights.md for this book. */
    char folder[128];
    book_folder(folder);
    char filepath[512];
    snprintf(filepath, sizeof(filepath), "/sdcard/user/notes/%s/highlights.md", folder);
    FILE* f = fopen(filepath, "r");
    if (!f) return;
    static char line[1152];
    int cur_ch = mos_reader_chapter_index();
    bool same_layout = false;
    int stored_ch = -1, stored_pg = -1;
    int cur_pg = mos_reader_current_page();
    while (fgets(line, sizeof(line), f)) {
        int ch, pg;
        if (sscanf(line, "## Chapter %d, page %d", &ch, &pg) == 2) {
            same_layout = (s_margin == 24 && s_font_size == 30 && !s_typeface);
            stored_ch = ch;
            stored_pg = pg;
            continue;
        }
        int size, face, margin;
        if (sscanf(line, "layout: %d %d %d", &size, &face, &margin) == 3)
            same_layout = size == s_font_size && face == s_typeface && margin == s_margin;
        if (same_layout && strncmp(line, "rects:", 6) == 0 && stored_ch == cur_ch + 1 &&
            cur_pg > 0 && stored_pg == cur_pg) {
            /* parse rects */
            char* p = line + 6;
            while (*p && s_hl_overlay_count < HL_OVERLAYS_MAX) {
                int x, y, w, h;
                if (sscanf(p, " %d,%d,%d,%d;", &x, &y, &w, &h) == 4) {
                    /* advance p */
                    char* semi = strchr(p, ';');
                    if (semi) p = semi + 1; else break;
                    if (w <= 0 || h <= 0) continue;
                    lv_obj_t* box = mos_obj(s_layer);
                    lv_obj_set_pos(box, R_VIEW_X + x, R_VIEW_Y + y);
                    lv_obj_set_size(box, w, h);
                    /* Underline style (1-bit friendly): thin bar at the bottom. */
                    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
                    lv_obj_set_style_border_width(box, 0, 0);
                    lv_obj_t* bar = mos_obj(box);
                    lv_obj_set_pos(bar, 0, h - 3);
                    lv_obj_set_size(bar, w, 3);
                    lv_obj_set_style_bg_color(bar, lv_color_black(), 0);
                    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
                    s_hl_overlays[s_hl_overlay_count++] = box;
                } else {
                    break;
                }
            }
        }
    }
    fclose(f);
}

static void apply_page(void) {
    if (!s_image) return;
    mos_reader_page_t page;
    if (!mos_reader_page(&page) || !page.pixels || page.width <= 0 || page.height <= 0) {
        lv_image_cache_drop(&s_dsc);
        s_dsc = (lv_image_dsc_t){0};
        lv_image_set_src(s_image, NULL);
        if (s_footer) lv_label_set_text(s_footer, "No page to show");
        return;
    }
    lv_image_cache_drop(&s_dsc);
    s_dsc = (lv_image_dsc_t){0};
    s_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_dsc.header.cf = LV_COLOR_FORMAT_L8;
    s_dsc.header.flags = 0;
    s_dsc.header.w = (uint32_t)page.width;
    s_dsc.header.h = (uint32_t)page.height;
    s_dsc.header.stride = (uint32_t)page.width;
    s_dsc.data_size = (uint32_t)(page.width * page.height);
    s_dsc.data = page.pixels;
    lv_image_set_src(s_image, &s_dsc);
    lv_obj_set_pos(s_image, R_VIEW_X, R_VIEW_Y);
    lv_obj_set_size(s_image, page.width, page.height);
    refresh_footer();
    lv_obj_invalidate(s_image);
    highlights_render_page();
}

/* Drives the background book layout; when it lands, the page is shown again
 * (now with real page numbers, so Back reaches the start of the book). */
static void poll_card_art(void);
static void layout_timer_cb(lv_timer_t* t) {
    (void)t;
    if (!s_reading || !s_image || s_selection.active || s_menu || s_drag_phrase) return;
    poll_card_art();
    if (!mos_reader_layout_poll()) return;
    lv_image_cache_drop(&s_dsc);
    apply_page();
}

static bool turn_page(bool next) {
    if (!s_reading || !mos_reader_is_open()) return false;
    if (s_hl_view) { lv_obj_delete(s_hl_view); s_hl_view = NULL; }
    selection_clear(true);
    lv_image_cache_drop(&s_dsc);
    const bool ok = next ? mos_reader_next_page() : mos_reader_prev_page();
    if (!ok) {
        mos_ui_toast(next ? "End of book" : "Start of book");
        return false;
    }
    apply_page();
    mos_display_request_transition();
    return true;
}

static void menu_action(lv_event_t* e);
static void menu_build(void);

static void reader_pressed(lv_event_t* e) {
    (void)e;
    s_long_press_consumed = false;
}

static void vocab_finalize_popup(void);

static void reader_drag_extend(lv_event_t* e) {
    (void)e;
    if (!s_drag_phrase || !s_passage_valid) return;
    int x = 0, y = 0;
    if (!event_page_point(&x, &y)) return;
    mos_reader_text_pos_t pos;
    if (!mos_reader_word_pos_at(x, y, true, &pos)) return;
    if (pos.line == s_sel_focus.line && pos.start == s_sel_focus.start) return;
    s_sel_focus = pos;
    static mos_reader_passage_t next;
    if (!mos_reader_passage(s_sel_anchor, s_sel_focus, &next)) return;
    s_passage = next;
    selection_draw_marks();
}

static void reader_drag_release(lv_event_t* e) {
    (void)e;
    if (!s_drag_phrase) return;
    s_drag_phrase = false;
    vocab_finalize_popup();
}

static bool select_word(int x, int y, bool tentative) {
    const bool reuse = tentative && s_tentative && s_sel_layer && !s_sel_card;
    if (!s_reading || !s_layer || s_menu || (s_selection.active && !reuse)) return false;
    if (x < -12 || x > R_VIEW_W + 12 || y < 0 || y >= R_VIEW_H) return false;
    mos_reader_text_pos_t pos;
    if (!mos_reader_word_pos_at(x, y, true, &pos) ||
        !mos_reader_passage(pos, pos, &s_passage)) return false;
    const mos_reader_selection_rect_t r = s_passage.lines[0];
    if (x < r.x - 16 || x > r.x + r.w + 16 || y < r.y - 12 || y > r.y + r.h + 12)
        return false;
    s_sel_anchor = s_sel_focus = pos;
    s_passage_valid = true;
    s_selection.active = true;
    s_tentative = tentative;
    s_drag_phrase = !tentative;
    if (tentative && !reuse) selection_build_ui();
    else selection_draw_marks();
    return true;
}

static void reader_long_press(lv_event_t* e) {
    (void)e;
    if (!s_reading || !s_layer || s_menu || s_selection.active) return;
    int x, y;
    if (!event_page_point(&x, &y)) return;
    s_long_press_consumed = true;
    if (!select_word(x, y, false)) menu_build();
}

static void reader_tap(lv_event_t* e) {
    (void)e;
    if (s_long_press_consumed) {
        s_long_press_consumed = false;
        return;
    }
    if (s_selection.active || s_menu) return;
    int x, y;
    if (!event_page_point(&x, &y)) return;
    if (select_word(x, y, true)) return;
    // Only blank edges turn on a tap. Words near either edge remain selectable.
    if (x + R_VIEW_X < 684/4) turn_page(false);
    else if (x + R_VIEW_X > 684*3/4) turn_page(true);
}

static void change_layout(int size, int typeface, int margin) {
    if (!s_reading || !s_path[0]) return;
    if (typeface >= FACE_COUNT && size < 20) size = 20;
    if (size == s_font_size && typeface == s_typeface && margin == s_margin) return;
    char previous[sizeof(s_vector_name)];
    strcpy(previous, s_vector_name);
    const char* chosen = NULL;
    if (typeface >= FACE_COUNT && typeface != s_typeface) {
        for (int i=0; i<s_vector_count; i++)
            if (s_vectors[i].id == typeface) chosen = s_vectors[i].name;
        if (!chosen) return;
    }
    if (!mos_reader_save_progress()) {
        mos_ui_toast("Cannot save reading position");
        return;
    }
    selection_clear(true);
    const int old_size = s_font_size, old_face = s_typeface, old_margin = s_margin;
    lv_image_cache_drop(&s_dsc);
    mos_reader_close();
    s_margin = margin;
    s_font_size = size;
    if (chosen) strcpy(s_vector_name, chosen);
    s_typeface = typeface;
    select_typeface();
    bool changed = s_typeface == typeface && mos_reader_open(s_path, s_font_size);
    if (!changed) {
        const bool missing_font = typeface >= 2 && mos_reader_sd_font_failed();
        s_margin = old_margin;
        s_font_size = old_size;
        strcpy(s_vector_name, previous);
        s_typeface = old_face;
        select_typeface();
        if (!mos_reader_open(s_path, s_font_size)) {
            close_menu_now();
            s_reading = false;
            s_path[0] = '\0';
            library_scan();
            library_show();
            mos_ui_toast("Could not reopen book");
            mos_display_request_transition();
            return;
        }
        mos_ui_toast(missing_font ? "Check the SD font or download it again" : "Could not change font");
    }
    close_menu_now();
    apply_page();
    lv_obj_set_pos(s_footer, R_VIEW_X, R_FOOTER_Y);
    lv_obj_set_width(s_footer, R_VIEW_W);
    if (changed) {
        bool saved = mos_svc_settings_set_int("reader.font_size", s_font_size);
        if (s_typeface >= FACE_COUNT)
            saved = mos_svc_settings_set("reader.sd_font", s_vector_name) && saved;
        saved = mos_svc_settings_set_int("reader.typeface", s_typeface) && saved;
        saved = mos_svc_settings_set_int("reader.margin", s_margin) && saved;
        if (!saved) mos_ui_toast("Font changed but could not be saved");
    }
    mos_display_request_transition();
}

static void change_typography(int size, int typeface) {
    change_layout(size, typeface, s_margin);
}

static void change_font_size(int delta) {
    int idx = 0;
    for (int i = 0; i < SIZE_COUNT; ++i) if (s_sizes[i] == s_font_size) idx = i;
    idx += delta;
    if (idx < 0) idx = 0;
    if (idx >= SIZE_COUNT) idx = SIZE_COUNT - 1;
    if (s_sizes[idx] == s_font_size || (!idx && s_font_size == 20)) {
        mos_ui_toast(delta > 0 ? "Largest text size" : "Smallest text size");
        return;
    }
    change_typography(s_sizes[idx], s_typeface);
}

static int s_hl_first;
static void highlights_show(void);
static void highlights_page_cb(lv_event_t* e) {
    s_hl_first += (int)(intptr_t)lv_event_get_user_data(e);
    highlights_show();
}

static void highlights_back_cb(lv_event_t* e) {
    (void)e;
    if (s_hl_view) { lv_obj_delete(s_hl_view); s_hl_view = NULL; }
    close_menu_now();
    menu_build();
    mos_display_request_transition();
}

static void highlight_item_cb(lv_event_t* e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_hl_count) return;
    if (s_hl_view) { lv_obj_delete(s_hl_view); s_hl_view = NULL; }
    close_menu_now();
    int chapter = s_hl_chapter[idx] - 1;
    if (mos_reader_seek(chapter, -1, s_hl_quote[idx]) == MOS_READER_SEEK_OK ||
        mos_reader_seek(chapter, s_hl_page[idx] > 0 ? s_hl_page[idx] : -1, NULL) == MOS_READER_SEEK_OK) {
        apply_page();
        mos_reader_save_progress();
    } else {
        mos_ui_toast("Could not seek to highlight");
    }
    selection_clear(true);
    mos_display_request_transition();
}

static void highlights_show(void) {
    if (s_hl_view) { lv_obj_delete(s_hl_view); s_hl_view = NULL; }
    close_menu_now();
    s_hl_count = 0;
    int total = 0;
    /* Read the book's highlights.md */
    char folder[128];
    book_folder(folder);
    char filepath[512];
    snprintf(filepath, sizeof(filepath), "/sdcard/user/notes/%s/highlights.md", folder);
    FILE* f = fopen(filepath, "r");
    if (f) {
        char line[256];
        int cur_ch = 0, cur_pg = 0;
        while (fgets(line, sizeof(line), f)) {
            int ch, pg;
            if (sscanf(line, "## Chapter %d, page %d", &ch, &pg) == 2) {
                cur_ch = ch; cur_pg = pg;
            } else if (line[0] == '>') {
                if (total++ < s_hl_first || s_hl_count == HL_MAX) continue;
                /* quote line */
                s_hl_chapter[s_hl_count] = cur_ch;
                s_hl_page[s_hl_count] = cur_pg;
                snprintf(s_hl_quote[s_hl_count], 96, "%.95s", line + 1);
                /* trim leading space */
                char* q = s_hl_quote[s_hl_count];
                while (*q == ' ') memmove(q, q + 1, strlen(q));
                /* truncate */
                q[strcspn(q, "\r\n")] = 0;
                if (strlen(q) > 90) {
                    int end = 90;
                    while (end && ((unsigned char)q[end] & 0xc0) == 0x80) --end;
                    q[end] = 0;
                }
                s_hl_count++;
            }
        }
        fclose(f);
    }

    s_hl_view = mos_obj(s_page);
    mos_card_style(s_hl_view, 0, 0);
    lv_obj_set_pos(s_hl_view, 0, 0);
    lv_obj_set_size(s_hl_view, 684, 1172);
    lv_obj_add_flag(s_hl_view, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t* ttl = mos_label(s_hl_view, "Highlights", reader_font(30, mos_font_title()));
    lv_obj_set_pos(ttl, 32, 24);
    reader_button(s_hl_view, "Back", 552, 20, 100, 56, highlights_back_cb, 0);
    if (s_hl_count == 0) {
        lv_obj_t* empty = mos_label(s_hl_view, "No highlights yet.", reader_font(25, mos_font_body()));
        lv_obj_set_pos(empty, 32, 120);
    }
    if (s_hl_first) reader_button(s_hl_view, "Previous", 32, 1040, 300, 72, highlights_page_cb, -HL_MAX);
    if (s_hl_first + HL_MAX < total)
        reader_button(s_hl_view, "Next", 352, 1040, 300, 72, highlights_page_cb, HL_MAX);
    for (int i = 0; i < s_hl_count; ++i) {
        char btnlabel[128];
        snprintf(btnlabel, sizeof(btnlabel), "Ch%d p%d: %.95s", s_hl_chapter[i], s_hl_page[i], s_hl_quote[i]);
        lv_obj_t* b = mos_obj(s_hl_view);
        mos_card_style(b, 6, 1);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(b, 32, 100 + i * 80);
        lv_obj_set_size(b, 620, 72);
        lv_obj_t* lbl = mos_label(b, btnlabel, mos_font_caption());
        lv_obj_set_pos(lbl, 12, 8);
        lv_obj_set_size(lbl, 596, 54);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_add_event_cb(b, highlight_item_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
    }
    mos_display_request_transition();
}

/* Contents: the book's sections, a screen at a time (no scrolling on
 * e-ink). Row -1 is the start of the book. Uses s_hl_view as its layer, so a
 * page turn or Back closes it like the Highlights list. */
#define TOC_ROWS 11
static int s_toc_first;
static void contents_show(void);

static void contents_item_cb(lv_event_t* e) {
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_hl_view) { lv_obj_delete(s_hl_view); s_hl_view = NULL; }
    close_menu_now();
    selection_clear(true);
    const mos_reader_seek_status_t st = idx < 0 ? mos_reader_seek_chapter(0) : mos_reader_seek_toc(idx);
    if (st == MOS_READER_SEEK_OK) {
        lv_image_cache_drop(&s_dsc);
        apply_page();
        mos_reader_save_progress();
    } else {
        mos_ui_toast("Could not open that section");
    }
    mos_display_request_transition();
}

static void contents_page_cb(lv_event_t* e) {
    const int delta = (int)(intptr_t)lv_event_get_user_data(e);
    s_toc_first += delta * TOC_ROWS;
    contents_show();
}

static void contents_show(void) {
    if (s_hl_view) { lv_obj_delete(s_hl_view); s_hl_view = NULL; }
    close_menu_now();
    const int count = mos_reader_toc_count();
    /* Row list: -1 (start of book), then 0..count-1. */
    const int rows = count + 1;
    if (s_toc_first < 0) s_toc_first = 0;
    if (s_toc_first >= rows) s_toc_first = ((rows - 1) / TOC_ROWS) * TOC_ROWS;
    s_hl_view = mos_obj(s_page);
    mos_card_style(s_hl_view, 0, 0);
    lv_obj_set_pos(s_hl_view, 0, 0);
    lv_obj_set_size(s_hl_view, 684, 1172);
    lv_obj_add_flag(s_hl_view, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t* ttl = mos_label(s_hl_view, "Contents", reader_font(30, mos_font_title()));
    lv_obj_set_pos(ttl, 32, 24);
    reader_button(s_hl_view, "Back", 552, 20, 100, 56, highlights_back_cb, 0);
    const int current = mos_reader_toc_index();
    for (int r = 0; r < TOC_ROWS && s_toc_first + r < rows; ++r) {
        const int idx = s_toc_first + r - 1;
        char label[160];
        const int depth = idx < 0 ? 0 : mos_reader_toc_depth(idx);
        const int indent = (depth > 3 ? 3 : depth) * 28;
        if (idx < 0) {
            snprintf(label, sizeof(label), "Start of the book");
        } else {
            const char* t = mos_reader_toc_title(idx);
            snprintf(label, sizeof(label), "%s%.150s", idx == current ? "> " : "", t[0] ? t : "Untitled section");
        }
        lv_obj_t* b = mos_obj(s_hl_view);
        mos_card_style(b, 6, 1);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(b, 32 + indent, 100 + r * 84);
        lv_obj_set_size(b, 620 - indent, 76);
        lv_obj_t* lbl = mos_label(b, label, reader_font(25, mos_font_body()));
        lv_obj_set_pos(lbl, 14, 16);
        lv_obj_set_width(lbl, 592 - indent);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_add_event_cb(b, contents_item_cb, LV_EVENT_CLICKED, (void*)(intptr_t)idx);
    }
    if (count == 0) {
        lv_obj_t* hint = mos_label(s_hl_view, "This book has no list of sections.", mos_font_caption());
        lv_obj_set_pos(hint, 32, 200);
    }
    if (s_toc_first > 0) reader_button(s_hl_view, "Previous", 32, 1040, 300, 72, contents_page_cb, -1);
    if (s_toc_first + TOC_ROWS < rows) reader_button(s_hl_view, "Next", 352, 1040, 300, 72, contents_page_cb, 1);
    mos_display_request_transition();
}

#define VECTOR_ROWS 10
static void vector_picker(int page);
static void font_status(lv_timer_t* timer) {
    mos_update_status_t st;
    mos_update_status(&st);
    if (st.busy) return;
    lv_timer_delete(timer);
    s_font_timer = NULL;
    if (s_picker_visible && s_menu) {
        scan_vectors();
        vector_picker(s_vector_page);
    }
    mos_ui_toast(st.failed ? "Check Wi-Fi and the PC font bundle" : "Font installed. Tap to read.");
}

static void vector_click(lv_event_t* e) {
    int op = (int)(intptr_t)lv_event_get_user_data(e);
    if (op == -1) {
        close_menu_now();
        menu_build();
    } else if (op == -2 || op == -3) {
        vector_picker(s_vector_page + (op == -2 ? -1 : 1));
    } else if (op >= 0 && op < s_vector_count) {
        if (!s_vectors[op].installed) {
            if (s_font_timer || !mos_update_font_start(s_vectors[op].name)) {
                mos_ui_toast("Update busy. Try again shortly.");
                return;
            }
            strcpy(s_downloading, s_vectors[op].name);
            s_font_timer = lv_timer_create(font_status, 1200, NULL);
            vector_picker(s_vector_page);
        } else if (s_typeface == s_vectors[op].id) {
            close_menu_now();
            mos_display_request_transition();
        } else change_typography(s_font_size, s_vectors[op].id);
    }
}

static void vector_picker(int page) {
    close_menu_now();
    s_menu = mos_obj(s_page);
    mos_card_style(s_menu, 0, 0);
    lv_obj_set_pos(s_menu, 0, 0);
    lv_obj_set_size(s_menu, 684, 1172);
    lv_obj_add_flag(s_menu, LV_OBJ_FLAG_CLICKABLE);
    s_picker_visible = true;
    s_vector_page = page;
    int start = page * VECTOR_ROWS;
    char line[160];
    snprintf(line, sizeof(line), "SD fonts    %d / %d", page+1,
             s_vector_count ? (s_vector_count+VECTOR_ROWS-1)/VECTOR_ROWS : 1);
    lv_obj_set_pos(mos_label(s_menu, line, mos_font_title()), 32, 32);
    for (int i=start; i<s_vector_count && i<start+VECTOR_ROWS; ++i) {
        const char* name = s_vectors[i].name;
        const char* prefix = s_vectors[i].installed ? "" :
            s_font_timer && !strcmp(name, s_downloading) ? "Loading   " : "Get   ";
        snprintf(line, sizeof(line), "%s%.*s", prefix, (int)strlen(name)-4, name);
        lv_obj_t* b = reader_button(s_menu, line, 32, 104+(i-start)*84, 620, 74, vector_click, i);
        lv_obj_t* label = lv_obj_get_child(b, 0);
        lv_obj_set_width(label, 574);
        lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
        if (s_typeface == s_vectors[i].id) mos_invert(b, true);
    }
    if (!s_vector_count) {
        lv_obj_set_pos(mos_label(s_menu, "Add .ttf or .otf files to the SD card", mos_font_body()), 32, 160);
        lv_obj_set_pos(mos_label(s_menu, "/metalio/e-ink/fonts/", mos_font_body()), 32, 216);
    }
    if (page) reader_button(s_menu, "Previous", 32, 952, 190, 74, vector_click, -2);
    reader_button(s_menu, "Menu", 247, 952, 190, 74, vector_click, -1);
    if (start+VECTOR_ROWS < s_vector_count)
        reader_button(s_menu, "Next", 462, 952, 190, 74, vector_click, -3);
    mos_invert(reader_button(s_menu, "Resume", 32, 1048, 620, 94, menu_action, 2), true);
    mos_display_request_transition();
}

static void menu_action(lv_event_t* e) {
    const int op = (int)(intptr_t)lv_event_get_user_data(e);
    if (op == 0) { /* Library */
        mos_reader_save_progress();
        selection_clear(true);
        mos_reader_close();
        s_reading = false;
        s_path[0] = '\0';
        close_menu_now();
        library_scan();
        library_show();
        mos_display_request_transition();
    } else if (op == 1) { /* Home */
        mos_shell_home();
    } else if (op == 2) { /* Close menu */
        close_menu_now();
        mos_display_request_transition();
    } else if (op == 3) {
        change_font_size(-1);
    } else if (op == 4) {
        change_font_size(1);
    } else if (op == 13) {
        scan_vectors();
        int page = 0;
        for (int i=0; i<s_vector_count; ++i)
            if (s_vectors[i].id == s_typeface) page = i / VECTOR_ROWS;
        vector_picker(page);
    } else if (op >= 30 && op < 30 + FACE_COUNT) {
        change_typography(s_font_size == 20 ? 18 : s_font_size, op - 30);
    } else if (op == 10) {
        editor_show(false);
    } else if (op == 11 || op == 12) {
        change_layout(s_font_size, s_typeface, LV_CLAMP(8, s_margin + (op == 11 ? -8 : 8), 64));
    } else if (op >= 20 && op < 20 + SIZE_COUNT) {
        change_typography(s_sizes[op - 20], s_typeface);
    } else if (op == 9) { /* Contents: open on the current section's screen */
        const int cur = mos_reader_toc_index();
        s_toc_first = cur >= 0 ? ((cur + 1) / TOC_ROWS) * TOC_ROWS : 0;
        contents_show();
    } else if (op == 8) { /* Highlights */
        s_hl_first = 0;
        close_menu_now();
        highlights_show();
    } else if (op == 7) { /* Follow toggle */
        if (s_follow) {
            follow_reset();
            close_menu_now();
            mos_ui_toast("Follow off");
        } else {
            s_follow_state = heap_caps_malloc(sizeof(*s_follow_state), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_follow_state) {
                follow_evaluate();
                s_follow = s_follow_state->associated && s_follow_state->mapping_enabled;
            }
            close_menu_now();
            if (!s_follow_state) mos_ui_toast("Not enough memory for Follow");
            else if (s_follow_state->status[0]) mos_ui_toast(s_follow_state->status);
            else mos_ui_toast(s_follow ? "Follow on" : "Follow unavailable");
            if (!s_follow) follow_reset();
        }
        mos_display_request_transition();
    }
}

static void menu_build(void) {
    if (!s_page || s_menu) return;
    s_menu = mos_obj(s_page);
    mos_card_style(s_menu, 0, 0);
    lv_obj_set_pos(s_menu, 0, 0);
    lv_obj_set_size(s_menu, 684, 1172);
    lv_obj_add_flag(s_menu, LV_OBJ_FLAG_CLICKABLE);

    char line[192];
    lv_obj_t* title = mos_label(s_menu, mos_reader_title(), reader_font(30, mos_font_title()));
    lv_obj_set_pos(title, 32, 26);
    lv_obj_set_size(title, 620, 48);
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
    int pct = mos_reader_progress_x10();
    snprintf(line, sizeof(line), "%d%%   /   %.155s", pct < 0 ? 0 : pct / 10, mos_reader_chapter_title());
    lv_obj_t* chapter = mos_label(s_menu, line, mos_font_caption());
    lv_obj_set_pos(chapter, 32, 82);
    lv_obj_set_size(chapter, 620, 36);
    lv_label_set_long_mode(chapter, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_t* track = mos_obj(s_menu);
    mos_card_style(track, 0, 1);
    lv_obj_set_pos(track, 32, 130);
    lv_obj_set_size(track, 620, 8);
    if (pct > 0) {
        lv_obj_t* fill = mos_obj(track);
        lv_obj_set_size(fill, 618 * pct / 1000, 6);
        mos_invert(fill, true);
    }
    reader_button(s_menu, "Library", 32, 166, 300, 80, menu_action, 0);
    reader_button(s_menu, "Contents", 352, 166, 300, 80, menu_action, 9);
    reader_button(s_menu, "Highlights", 32, 260, 300, 80, menu_action, 8);
    reader_button(s_menu, "New note", 352, 260, 300, 80, menu_action, 10);
    snprintf(line, sizeof(line), "Text     %s    /    %d px", typeface_name(), s_font_size);
    lv_obj_t* current = mos_label(s_menu, line, mos_font_body());
    lv_obj_set_pos(current, 32, 377);
    lv_obj_set_width(current, 405);
    lv_label_set_long_mode(current, LV_LABEL_LONG_MODE_DOTS);
    reader_button(s_menu, "SD fonts", 462, 352, 190, 74, menu_action, 13);
    for (int i = 0; i < SIZE_COUNT; ++i) {
        int px = i == 0 && s_typeface >= FACE_COUNT ? 20 : s_sizes[i];
        snprintf(line, sizeof(line), "%d", px);
        lv_obj_t* b = reader_button(s_menu, line, 32 + (i%5)*126, 438 + (i/5)*84,
                                    116, 74, menu_action, 20+i);
        if (s_sizes[i] == s_font_size || (i == 0 && s_font_size == 20)) {
            mos_invert(b, true);
            lv_obj_set_style_text_color(lv_obj_get_child(b, 0), lv_color_white(), 0);
        }
    }
    for (int i = 0; i < FACE_COUNT; ++i) {
        lv_obj_t* face = reader_button(s_menu, s_faces[i], 32 + (i%2)*320, 620 + (i/2)*84,
                                       300, 74, menu_action, 30+i);
        if (s_typeface == i) mos_invert(face, true);
    }
    snprintf(line, sizeof(line), "Side margins    %d px", s_margin);
    lv_obj_set_pos(mos_label(s_menu, line, mos_font_body()), 32, 816);
    reader_button(s_menu, "-", 400, 792, 116, 76, menu_action, 11);
    reader_button(s_menu, "+", 536, 792, 116, 76, menu_action, 12);
    reader_button(s_menu, s_follow ? "Stop following" : "Follow audio",
                  32, 888, 300, 74, menu_action, 7);
    reader_button(s_menu, "Home", 352, 888, 300, 74, menu_action, 1);
    lv_obj_set_pos(mos_label(s_menu, "Tap to select. Hold for actions. Swipe to turn.",
                             mos_font_caption()), 32, 986);
    mos_invert(reader_button(s_menu, "Resume", 32, 1048, 620, 94, menu_action, 2), true);
    mos_display_request_transition();
}

/* ---- Read-along Follow glue (M5b) ---- */
/* Thin wrappers around shell_follow.h. */

static void follow_reset(void) {
    s_follow = false;
    free(s_follow_state);
    s_follow_state = NULL;
    s_follow_audio_path[0] = '\0';
    s_follow_audio_rev = 0;
    s_follow_have_rev = false;
}

static void follow_evaluate(void) {
    shell_follow_reset(s_follow_state);
    if (!mos_audio_session_get) { snprintf(s_follow_state->status, sizeof(s_follow_state->status), "Audio session unavailable"); return; }
    mos_audio_session_t sess;
    memset(&sess, 0, sizeof(sess));
    sess.struct_size = sizeof(sess);
    sess.version = MOS_AUDIO_SESSION_VERSION;
    if (mos_audio_session_get(&sess, sizeof(sess)) != MOS_OK || sess.source != MOS_AUDIO_SOURCE_BOOK) {
        shell_follow_reset(s_follow_state);
        snprintf(s_follow_state->status, sizeof(s_follow_state->status), "No audiobook session");
        return;
    }
    char folderpath[SHELL_FOLLOW_PATH_MAX];
    if (!shell_follow_folder(sess.path, folderpath)) {
        snprintf(s_follow_state->status, sizeof(s_follow_state->status), "Not an audiobook path");
        return;
    }

    char jsonpath[1024];
    snprintf(jsonpath, sizeof(jsonpath), "%s/book.json", folderpath);
    FILE* f = fopen(jsonpath, "rb");
    if (!f) { shell_follow_reset(s_follow_state); snprintf(s_follow_state->status, sizeof(s_follow_state->status), "Audio only (no book.json)"); return; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0 || sz > 65536) { fclose(f); shell_follow_reset(s_follow_state); snprintf(s_follow_state->status, sizeof(s_follow_state->status), "Audio only (book.json too large)"); return; }
    fseek(f, 0, SEEK_SET);
    char* buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    shell_follow_parse(buf, n, s_follow_state);
    free(buf);

    shell_follow_associate(s_follow_state, s_path);

    if (s_follow_state->associated && s_follow_state->mapping_enabled) {
        int idx = shell_follow_find_audio(s_follow_state, sess.path, folderpath);
        shell_follow_update(s_follow_state, idx);
        if (idx >= 0 && s_follow_state->text_chapter >= 0 && s_follow_state->text_chapter < mos_reader_chapter_count()) {
            mos_reader_seek_chapter(s_follow_state->text_chapter);
            mos_reader_save_progress();
            apply_page();
        }
        snprintf(s_follow_audio_path, sizeof(s_follow_audio_path), "%s", sess.path);
        s_follow_audio_rev = sess.revision;
        s_follow_have_rev = true;
    }
}

static void follow_timer_cb(lv_timer_t* t) {
    (void)t;
    if (!s_follow || !s_reading || s_menu || s_selection.active || s_hl_view) return;
    if (!mos_audio_session_get) return;
    mos_audio_session_t sess;
    memset(&sess, 0, sizeof(sess));
    sess.struct_size = sizeof(sess);
    sess.version = MOS_AUDIO_SESSION_VERSION;
    if (mos_audio_session_get(&sess, sizeof(sess)) != MOS_OK) return;
    if (sess.source != MOS_AUDIO_SOURCE_BOOK) return;
    if (s_follow_have_rev && sess.revision == s_follow_audio_rev) return;
    int path_changed = strcmp(sess.path, s_follow_audio_path) != 0;
    s_follow_audio_rev = sess.revision;
    s_follow_have_rev = true;
    if (!path_changed) return;
    /* The loaded map belongs to the previous session folder. Never rebase
     * its relative filenames onto a new book, even if both use 01.mp3. */
    char folder[SHELL_FOLLOW_PATH_MAX], next[SHELL_FOLLOW_PATH_MAX];
    if (!shell_follow_folder(s_follow_audio_path, folder) ||
        !shell_follow_folder(sess.path, next) || strcmp(folder, next) != 0) {
        follow_reset();
        mos_ui_toast("Audiobook changed. Follow off.");
        return;
    }
    snprintf(s_follow_audio_path, sizeof(s_follow_audio_path), "%s", sess.path);
    if (!s_follow_state->mapping_enabled || !s_follow_state->associated) return;
    int idx = shell_follow_find_audio(s_follow_state, sess.path, folder);
    if (idx < 0) return;
    shell_follow_update(s_follow_state, idx);
    if (s_follow_state->text_chapter < 0) return;
    if (s_follow_state->text_chapter >= mos_reader_chapter_count()) return;
    mos_reader_seek_chapter(s_follow_state->text_chapter);
    mos_reader_save_progress();
    apply_page();
    mos_ui_toast("Read-along: followed chapter");
    mos_display_request_transition();
}

// The home and shade cards can outlive the library widgets. Give them a
// separate, reusable half-size raster keyed to the exact current book.
static lv_image_dsc_t s_card_art;
static char s_card_path[512];
static bool s_need_card_art;
static void remember_cover(const char* path, const uint8_t* pixels) {
    enum { W = MOS_COVER_W / 2, H = MOS_COVER_H / 2 };
    if (!s_card_art.data)
        s_card_art.data = heap_caps_malloc(W*H, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_card_art.data) return;
    lv_image_cache_drop(&s_card_art);
    s_card_art.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_card_art.header.cf = LV_COLOR_FORMAT_L8;
    s_card_art.header.w = s_card_art.header.stride = W;
    s_card_art.header.h = H;
    s_card_art.data_size = W*H;
    // Average each 2x2 cell to avoid sampling only one phase of the dither.
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const uint8_t* p = pixels + 2*y*MOS_COVER_W + 2*x;
            ((uint8_t*)s_card_art.data)[y*W+x] =
                (p[0] + p[1] + p[MOS_COVER_W] + p[MOS_COVER_W+1]) / 4;
        }
    }
    snprintf(s_card_path, sizeof(s_card_path), "%s", path);
}

const lv_image_dsc_t* mos_shell_reader_card_art(void) {
    char path[512];
    if (!s_card_path[0] || !mos_svc_settings_get("reader.path", path, sizeof(path)) ||
        strcmp(path, s_card_path)) return NULL;
    return &s_card_art;
}

static void open_book(const char* path) {
    if (!path || !path[0] || strlen(path) >= sizeof(s_path)) return;
    selection_clear(true);
    ESP_LOGI(R_TAG, "opening book internal_free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    select_typeface();
    bool opened = mos_reader_open(path, s_font_size);
    if (!opened && s_typeface >= 2 && mos_reader_sd_font_failed()) {
        s_typeface = 1;
        if (s_font_size == 20) s_font_size = 18;
        select_typeface();
        opened = mos_reader_open(path, s_font_size);
        if (opened) mos_ui_toast("Using Montserrat. Check for font updates");
    }
    if (!opened) {
        mos_reading_context_clear();
        mos_ui_toast(mos_reader_error());
        mos_display_request_transition();
        return;
    }
    snprintf(s_path, sizeof(s_path), "%s", path);
    s_reading = true;
    s_need_card_art = strcmp(s_card_path, s_path) != 0;
    covers_stop();
    s_follow = false;
    s_follow_have_rev = false;
    s_follow_audio_path[0] = '\0';
    follow_reset();
    close_menu_now();
    s_long_press_consumed = false;

    lv_obj_clean(s_page);
    s_library = NULL;
    s_menu = NULL;
    /* Overlays belonged to the previous s_layer and are now freed; drop refs. */
    for (int i = 0; i < s_hl_overlay_count; ++i) s_hl_overlays[i] = NULL;
    s_hl_overlay_count = 0;
    s_layer = mos_obj(s_page);
    lv_obj_set_size(s_layer, 684, 1172);
    s_image = lv_image_create(s_layer);
    lv_obj_remove_flag(s_image, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_layer, reader_tap, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_layer, reader_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_layer, reader_long_press, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_add_event_cb(s_layer, reader_drag_extend, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_layer, reader_drag_release, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_layer, reader_drag_release, LV_EVENT_PRESS_LOST, NULL);
    s_footer = mos_label(s_layer, "", reader_font(25, mos_font_caption()));
    lv_obj_set_width(s_footer, R_VIEW_W);
    lv_obj_set_pos(s_footer, R_VIEW_X, R_FOOTER_Y);
    lv_label_set_long_mode(s_footer, LV_LABEL_LONG_MODE_DOTS);
    if (s_follow_timer) { lv_timer_delete(s_follow_timer); s_follow_timer = NULL; }
    s_follow_timer = lv_timer_create(follow_timer_cb, 2000, NULL);
    if (s_follow_timer) lv_timer_set_repeat_count(s_follow_timer, -1);
    if (!s_layout_timer) s_layout_timer = lv_timer_create(layout_timer_cb, 300, NULL);
    apply_page();
    mos_display_request_transition();
}

static lv_timer_t* s_cover_timer;
static lv_obj_t* s_tiles[R_ROWS];
static lv_obj_t* s_names[R_ROWS];
static lv_obj_t* s_fallbacks[R_ROWS];
static lv_obj_t* s_authors[R_ROWS];
static lv_image_dsc_t s_covers[R_ROWS];
static int s_cover_next;
static int s_recent = -1;

static void row_cb(lv_event_t* e) {
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_book_count) return;
    const char* path = s_books[idx].path;
    const lv_image_dsc_t* art = &s_covers[idx % R_ROWS];
    if (art->data_size) remember_cover(path, art->data);
    open_book(path);
}

// Resume on boot bypasses the library. Reuse its first buffer while there
// are no tiles, and stop polling after one success or failure.
static void poll_card_art(void) {
    if (!s_need_card_art || s_library) return;
    static mos_reader_book_t current;
    snprintf(current.path, sizeof(current.path), "%s", s_path);
    lv_image_dsc_t* d = &s_covers[0];
    if (!d->data) d->data = heap_caps_malloc(MOS_COVER_W * MOS_COVER_H,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int result = d->data ? mos_reader_cover(&current, (uint8_t*)d->data) : -1;
    if (result > 0) remember_cover(s_path, d->data);
    if (result) s_need_card_art = false;
}

static void covers_stop(void) {
    if (s_cover_timer) lv_timer_delete(s_cover_timer);
    s_cover_timer = NULL;
    for (int i = 0; i < R_ROWS; ++i) {
        if (s_covers[i].data) lv_image_cache_drop(&s_covers[i]);
        s_tiles[i] = NULL;
    }
}

static void covers_poll(lv_timer_t* t) {
    int first = s_lib_page * R_ROWS;
    while (s_cover_next < R_ROWS && first + s_cover_next < s_book_count) {
        int i = s_cover_next;
        mos_reader_book_t* book = &s_books[first+i];
        lv_image_dsc_t* d = &s_covers[i];
        if (!d->data) d->data = heap_caps_malloc(MOS_COVER_W * MOS_COVER_H,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        int result = d->data ? mos_reader_cover(book, (uint8_t*)d->data) : -1;
        if (!result) return;
        d->data_size = result > 0 ? MOS_COVER_W * MOS_COVER_H : 0;
        ++s_cover_next;
    }
    // Apply the visible page as a batch to avoid six separate e-ink refreshes.
    for (int i = 0; i < s_cover_next; ++i) {
        lv_image_dsc_t* d = &s_covers[i];
        const mos_reader_book_t* book = &s_books[first+i];
        lv_label_set_text(s_names[i], book->title);
        lv_label_set_text(s_fallbacks[i], book->title);
        if (s_authors[i]) lv_label_set_text(s_authors[i], book->author);
        if (!d->data_size) continue;
        d->header.magic = LV_IMAGE_HEADER_MAGIC;
        d->header.cf = LV_COLOR_FORMAT_L8;
        d->header.w = d->header.stride = MOS_COVER_W;
        d->header.h = MOS_COVER_H;
        lv_obj_t* art = lv_image_create(s_tiles[i]);
        lv_obj_remove_flag(art, LV_OBJ_FLAG_CLICKABLE);
        lv_image_set_src(art, d);
        lv_obj_set_pos(art, 8, 2);
    }
    lv_timer_delete(t);
    s_cover_timer = NULL;
}

static bool matches_title(const char* text) {
    if (!s_query[0]) return true;
    for (; *text; ++text) if (!strncasecmp(text, s_query, strlen(s_query))) return true;
    return false;
}

static void library_scan(void) {
    covers_stop();
    s_recent = -1;
    if (!s_books) {
        s_books = heap_caps_calloc(R_MAX_BOOKS, sizeof(*s_books), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_books) {
            s_book_count = 0;
            mos_ui_toast("Not enough memory to list books");
            return;
        }
    }
    // Include loose peer-reader EPUBs alongside user/books. Only fall back
    // to the preloaded stock shelf when neither location contains books.
    s_book_count = mos_reader_scan("/sdcard/user/books", s_books, R_MAX_BOOKS);
    s_book_count += mos_reader_scan("/sdcard", s_books + s_book_count, R_MAX_BOOKS - s_book_count);
    if (s_book_count <= 0) {
        s_book_count = mos_reader_scan("/sdcard/metalio/e-ink/books", s_books, R_MAX_BOOKS);
    }
    if (s_book_count < 0) s_book_count = 0;
    char last[512] = {0};
    mos_svc_settings_get("reader.path", last, sizeof(last));
    int count = 0;
    for (int i = 0; i < s_book_count; ++i) {
        const char* filename = strrchr(s_books[i].path, '/');
        if (!matches_title(s_books[i].title) && !(filename && matches_title(filename+1))) continue;
        if (count != i) s_books[count] = s_books[i];
        if (!strcmp(last, s_books[count].path)) s_recent = count;
        ++count;
    }
    s_book_count = count;
    if (s_recent > 0) {
        mos_reader_book_t recent = s_books[s_recent];
        memmove(s_books+1, s_books, s_recent * sizeof(*s_books));
        s_books[0] = recent;
        s_recent = 0;
    }
    s_lib_page = 0;
}

static void library_button(lv_event_t* e) {
    const int op = (int)(intptr_t)lv_event_get_user_data(e);
    if (op == -1) {
        mos_shell_home();
        return;
    }
    if (op == -5) { editor_show(true); return; }
    if (op == -2) {
        s_query[0] = 0;
        library_scan();
        library_show();
        mos_display_request_transition();
        return;
    }
    if (op == -3) {
        if (s_lib_page > 0) --s_lib_page;
        library_show();
        mos_display_request_transition();
    } else if (op == -4) {
        if ((s_lib_page + 1) * R_ROWS < s_book_count) ++s_lib_page;
        library_show();
        mos_display_request_transition();
    }
}

static void library_show(void) {
    if (!s_page) return;
    covers_stop();
    close_menu_now();
    selection_clear(true);
    lv_obj_clean(s_page);
    for (int i = 0; i < s_hl_overlay_count; ++i) s_hl_overlays[i] = NULL;
    s_hl_overlay_count = 0;
    s_layer = s_image = s_footer = NULL;
    s_library = mos_obj(s_page);
    lv_obj_set_size(s_library, 684, 1172);

    lv_obj_t* title = mos_label(s_library, MOS_READER_NAME, reader_font(30, mos_font_title()));
    lv_obj_set_pos(title, 32, 20);
    char line[192];
    snprintf(line, sizeof(line), "%d %s%s%s", s_book_count, s_book_count == 1 ? "book" : "books",
             s_query[0] ? " matching " : "", s_query);
    lv_obj_t* sub = mos_label(s_library, line, mos_font_caption());
    lv_obj_set_pos(sub, 32, 82);
    lv_obj_set_size(sub, 620, 38);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_MODE_DOTS);
    reader_button(s_library, "Home", 528, 14, 132, 64, library_button, -1);
    reader_button(s_library, "Find", 232, 14, 132, 64, library_button, -5);
    reader_button(s_library, s_query[0] ? "Clear" : "Rescan", 380, 14, 132, 64, library_button, -2);
    const int first = s_lib_page * R_ROWS;
    if (!s_book_count) {
        lv_obj_t* msg = mos_label(s_library, s_query[0] ? "No matches. Try another title or tap Clear."
                    : "Add EPUB or TXT files to user/books,\nthen tap Rescan.", mos_font_body());
        lv_obj_set_width(msg, 610);
        lv_obj_set_pos(msg, 32, 260);
    }
    for (int i = 0; i < R_ROWS && first+i < s_book_count; ++i) {
        const mos_reader_book_t* book = &s_books[first+i];
        lv_obj_t* tile = s_tiles[i] = mos_obj(s_library);
        s_covers[i].data_size = 0;
        lv_obj_set_pos(tile, 20 + (i%3)*222, 148 + (i/3)*440);
        lv_obj_set_size(tile, 200, 410);
        lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(tile, row_cb, LV_EVENT_CLICKED, (void*)(intptr_t)(first+i));
        lv_obj_t* frame = mos_obj(tile);
        mos_card_style(frame, 0, 2);
        lv_obj_set_pos(frame, 6, 0);
        lv_obj_set_size(frame, MOS_COVER_W+4, MOS_COVER_H+4);
        const char* ext = strrchr(book->path, '.');
        lv_obj_set_pos(mos_label(frame, ext ? ext+1 : "Book", mos_font_caption()), 14, 20);
        lv_obj_t* fallback = s_fallbacks[i] = mos_label(frame, book->title, reader_font(25, mos_font_body()));
        lv_obj_set_pos(fallback, 14, 84);
        lv_obj_set_size(fallback, 156, 150);
        lv_label_set_long_mode(fallback, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_t* name = s_names[i] = mos_label(tile, book->title, reader_font(25, mos_font_body()));
        lv_obj_set_pos(name, 6, 282);
        lv_obj_set_size(name, 188, 76);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
        s_authors[i] = NULL;
        if (first+i == s_recent) {
            snprintf(line, sizeof(line), "Resume  %d%%", (int)mos_svc_settings_get_int("reader.percent", 0));
            lv_obj_set_pos(mos_label(tile, line, mos_font_caption()), 6, 366);
        } else {
            s_authors[i] = mos_label(tile, book->author, reader_font(18, mos_font_caption()));
            lv_obj_set_pos(s_authors[i], 6, 366);
            lv_obj_set_size(s_authors[i], 188, 34);
            lv_label_set_long_mode(s_authors[i], LV_LABEL_LONG_MODE_DOTS);
        }
    }
    s_cover_next = 0;
    if (s_book_count) s_cover_timer = lv_timer_create(covers_poll, 100, NULL);
    int pages = (s_book_count + R_ROWS - 1) / R_ROWS;
    if (pages > 1) {
        if (s_lib_page) reader_button(s_library, "Previous", 24, 1050, 224, 80, library_button, -3);
        if (s_lib_page+1 < pages) reader_button(s_library, "Next", 436, 1050, 224, 80, library_button, -4);
        snprintf(line, sizeof(line), "%d / %d", s_lib_page+1, pages);
        lv_obj_set_pos(mos_label(s_library, line, mos_font_body()), 294, 1074);
    }
    mos_display_request_transition();
}

static void reader_position(int* chapter, int* page) {
    if (chapter) *chapter = -1;
    if (page) *page = -1;
    mos_reading_context_t ctx = {0};
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.version = MOS_READING_CONTEXT_VERSION;
    if (mos_reading_context_copy(&ctx, sizeof(ctx)) != MOS_OK ||
        (ctx.flags & MOS_READING_CTX_ACTIVE) == 0) {
        return;
    }
    if (chapter && (ctx.flags & MOS_READING_CTX_HAS_CHAPTER)) *chapter = ctx.chapter_index;
    if (page && (ctx.flags & MOS_READING_CTX_HAS_PAGE)) *page = ctx.page;
}

/* Exact return to a captured reading chapter/page using the public bounded
 * engine seek first, then the legacy bounded page-turn fallback for a future
 * chapter map where progress seek is unavailable. */
static bool restore_to_position(int want_chapter, int want_page) {
    if (want_chapter < 0) return true;
    int cur_ch = -1, cur_pg = -1;
    reader_position(&cur_ch, &cur_pg);
    if (cur_ch == want_chapter && (want_page < 1 || cur_pg == want_page)) return true;
    const int target_page = want_page >= 1 ? want_page : -1;
    if (mos_reader_seek(want_chapter, target_page, NULL) == MOS_READER_SEEK_OK) {
        apply_page();
        reader_position(&cur_ch, &cur_pg);
        if (cur_ch == want_chapter && (want_page < 1 || cur_pg == want_page)) return true;
    }
    int chapter = -1, page = -1;
    reader_position(&chapter, &page);
    bool moved = false;
    for (int step = 0; step < 1024; ++step) {
        if (chapter == want_chapter &&
            (want_page < 1 || page == want_page)) {
            if (moved) apply_page();
            return true;
        }
        bool forward;
        if (chapter < want_chapter) {
            forward = true;
        } else if (chapter > want_chapter) {
            forward = false;
        } else if (want_page >= 1 && page >= 1) {
            forward = page < want_page;
        } else {
            /* Same chapter and no target page known: position is sufficient. */
            if (moved) apply_page();
            return true;
        }
        if (!(forward ? mos_reader_next_page() : mos_reader_prev_page())) break;
        moved = true;
        reader_position(&chapter, &page);
    }
    if (moved) apply_page();
    return chapter == want_chapter && (want_page < 1 || page == want_page);
}

bool mos_shell_reader_intent_suspend(void) {
    if (!s_page || !s_reading || s_path[0] == '\0') return false;
    const bool saved = mos_reader_save_progress();
    int chapter = -1, page = -1;
    reader_position(&chapter, &page);
    snprintf(s_return_path, sizeof(s_return_path), "%s", s_path);
    s_return_chapter = chapter;
    s_return_page = page;
    s_return_valid = true;
    s_return_pending = true;
    if (s_selection.active) {
        s_return_selection = s_selection;
        s_return_has_selection = true;
    } else {
        s_return_has_selection = false;
    }
    if (!saved) {
        ESP_LOGW(R_TAG, "intent suspend progress save failed; using captured page");
    }
    ESP_LOGI(R_TAG, "intent suspend path=%s chapter=%d page=%d selection=%d", s_return_path,
             s_return_chapter, s_return_page, s_return_has_selection ? 1 : 0);
    return true;
}

void mos_shell_reader_discard_return(void) {
    s_return_pending = false;
    s_return_valid = false;
    s_return_has_selection = false;
    s_return_quote_pending = false;
    s_return_path[0] = '\0';
    s_return_chapter = -1;
    s_return_page = -1;
    memset(&s_return_selection, 0, sizeof(s_return_selection));
}

bool mos_shell_reader_request_open(const char* path, int chapter_index, const char* quote) {
    s_req_open_pending = false;
    s_req_open_path[0] = '\0';
    s_req_open_chapter = -1;
    s_req_open_quote[0] = '\0';
    if (!path || !path[0] || strlen(path) >= sizeof(s_req_open_path)) return false;
    if (chapter_index < -1) return false;
    if (!mos_reader_selection_quote_valid(quote)) return false;
    /* A fresh explicit open-book request must not be overridden by a stale
     * card/flashcard return snapshot. */
    mos_shell_reader_discard_return();
    snprintf(s_req_open_path, sizeof(s_req_open_path), "%s", path);
    s_req_open_chapter = chapter_index;
    if (quote && quote[0]) snprintf(s_req_open_quote, sizeof(s_req_open_quote), "%s", quote);
    s_req_open_pending = true;
    return true;
}

static const char* seek_failure_text(mos_reader_seek_status_t st) {
    switch (st) {
        case MOS_READER_SEEK_INVALID_ARGUMENT: return "Invalid chapter or quote request";
        case MOS_READER_SEEK_OUT_OF_RANGE: return "Chapter or page is outside this book";
        case MOS_READER_SEEK_UNSUPPORTED: return "Exact position is unsupported in this book";
        case MOS_READER_SEEK_NOT_FOUND: return "Could not find the requested chapter or quote";
        case MOS_READER_SEEK_AMBIGUOUS: return "The quote appears more than once in this chapter";
        case MOS_READER_SEEK_LIMIT: return "Requested position is beyond the bounded seek window";
        default: return "Could not seek to the requested position";
    }
}

bool mos_shell_reader_intent_open_book(const char* path, int chapter_index, const char* quote) {
    if (!path || !path[0] || strlen(path) >= sizeof(s_path)) return false;
    if (!mos_reader_selection_quote_valid(quote)) return false;
    if (!s_page || !s_reading || s_path[0] == '\0') return false;
    mos_shell_reader_discard_return();
    if (strcmp(path, s_path) == 0) {
        const mos_reader_seek_status_t st = mos_reader_seek(chapter_index, -1, quote);
        if (st != MOS_READER_SEEK_OK) {
            mos_ui_toast(seek_failure_text(st));
            return false;
        }
        selection_clear(true);
        apply_page();
        mos_reader_save_progress();
        return true;
    }

    int old_ch = -1, old_pg = -1;
    char old_path[512] = {0};
    snprintf(old_path, sizeof(old_path), "%s", s_path);
    reader_position(&old_ch, &old_pg);
    static vocab_selection_t fallback_sel;
    const bool had_sel = s_selection.active;
    if (had_sel) fallback_sel = s_selection;
    mos_reader_save_progress();
    selection_clear(true);

    open_book(path);
    if (s_reading) {
        const mos_reader_seek_status_t st = mos_reader_seek(chapter_index, -1, quote);
        if (st == MOS_READER_SEEK_OK) {
            apply_page();
            mos_reader_save_progress();
            return true;
        }
        mos_ui_toast(seek_failure_text(st));
        if (mos_reader_is_open()) mos_reader_close();
        s_reading = false;
        s_path[0] = '\0';
    }
    if (old_path[0]) {
        open_book(old_path);
        if (s_reading) {
            const bool exact = old_ch < 0 || restore_to_position(old_ch, old_pg);
            if (exact && had_sel) {
                s_selection = fallback_sel;
                selection_build_ui();
                mos_reading_context_set_quote(s_selection.selection.word);
            }
            if (exact) apply_page();
        }
    }
    return false;
}

bool mos_shell_reader_open(void) {
    if (!mos_hal_sd_ready()) {
        mos_reading_context_clear();
        s_return_pending = false;
        s_return_valid = false;
        s_return_has_selection = false;
        s_return_quote_pending = false;
        mos_ui_toast("Insert the SD card to read");
        return false;
    }
    (void)mos_reader_init();  /* Stock fonts are optional. Also primes SD access. */
    s_margin = mos_svc_settings_get_int("reader.margin", 24);
    if (s_margin < 8 || s_margin > 64) s_margin = 24;
    s_query[0] = 0;
    int saved_size = mos_svc_settings_get_int("reader.font_size", R_FONT_DEFAULT);
    s_font_size = R_FONT_DEFAULT;
    for (int i = 0; i < SIZE_COUNT; ++i) if (s_sizes[i] == saved_size) s_font_size = saved_size;
    s_typeface = mos_svc_settings_get_int("reader.typeface", 0);
    if (s_typeface < 0) s_typeface = 0;
    if (s_typeface >= FACE_COUNT) {
        if (!mos_svc_settings_get("reader.sd_font", s_vector_name, sizeof(s_vector_name)) ||
            !vector_name_ok(s_vector_name) || vector_id(s_vector_name) != s_typeface) s_typeface = 1;
        else if (saved_size == 20 || s_font_size < 20) s_font_size = 20;
    }
    s_page = mos_shell_app_root();
    s_reading = false;
    s_menu = NULL;
    s_library = NULL;
    s_layer = s_image = s_footer = NULL;
    s_lib_page = 0;
    s_path[0] = '\0';
    s_long_press_consumed = false;
    selection_clear(false);
    mos_reader_set_viewport(R_VIEW_W, R_VIEW_H);

    const bool restore = s_return_pending;
    const bool restore_quote_pending = s_return_quote_pending;
    /* Shell entry is serialized on the UI task. Keep bounded request-copy
     * scratch off its small stack; no pointers escape this synchronous call. */
    static char restore_path[512];
    restore_path[0] = 0;
    int restore_chapter = s_return_chapter;
    int restore_page = s_return_page;
    if (restore && s_return_valid) {
        snprintf(restore_path, sizeof(restore_path), "%s", s_return_path);
    }
    const bool restore_selection = restore && s_return_has_selection && restore_path[0];
    s_return_pending = false;
    s_return_valid = false;
    s_return_has_selection = false;
    s_return_quote_pending = false;

    const bool request_open = s_req_open_pending;
    static char request_path[512];
    static char request_quote[MOS_READER_SEEK_QUOTE_MAX + 1];
    request_path[0] = 0;
    request_quote[0] = 0;
    int request_chapter = s_req_open_chapter;
    if (request_open) {
        snprintf(request_path, sizeof(request_path), "%s", s_req_open_path);
        snprintf(request_quote, sizeof(request_quote), "%s", s_req_open_quote);
    }
    s_req_open_pending = false;
    s_req_open_path[0] = '\0';
    s_req_open_chapter = -1;
    s_req_open_quote[0] = '\0';

    if (restore && restore_path[0]) {
        open_book(restore_path);
        if (s_reading) {
            const bool exact =
                restore_chapter < 0 || restore_to_position(restore_chapter, restore_page);
            if (!exact) {
                ESP_LOGW(R_TAG, "intent restore position mismatch want_ch=%d want_page=%d",
                         restore_chapter, restore_page);
                mos_ui_toast("Could not restore the exact reading position");
            }
            if (restore_selection && exact) {
                s_selection = s_return_selection;
                selection_build_ui();
                mos_reading_context_set_quote(s_selection.selection.word);
            }
            if (restore_quote_pending) {
                s_return_quote_pending = false;
                mos_ui_toast("Returned from Notes");
            }
            ESP_LOGI(R_TAG, "intent restore path=%s chapter=%d page=%d selection=%d",
                     restore_path, restore_chapter, restore_page,
                     restore_selection && exact ? 1 : 0);
            return true;
        }
        if (mos_reader_is_open()) mos_reader_close();
        s_reading = false;
        s_path[0] = '\0';
        library_scan();
        library_show();
        return false;
    }
    if (request_open && request_path[0]) {
        open_book(request_path);
        if (s_reading) {
            const mos_reader_seek_status_t st =
                mos_reader_seek(request_chapter, -1,
                                request_quote[0] ? request_quote : NULL);
            if (st == MOS_READER_SEEK_OK) {
                apply_page();
                mos_reader_save_progress();
                ESP_LOGI(R_TAG, "intent open book path=%s chapter=%d quote=%s",
                         request_path, request_chapter, request_quote[0] ? "yes" : "no");
                return true;
            }
            mos_ui_toast(seek_failure_text(st));
            ESP_LOGW(R_TAG, "intent open book failed path=%s chapter=%d status=%d",
                     request_path, request_chapter, (int)st);
            selection_clear(true);
            if (mos_reader_is_open()) mos_reader_close();
            s_reading = false;
            s_path[0] = '\0';
            return false;
        }
        if (mos_reader_is_open()) mos_reader_close();
        s_reading = false;
        s_path[0] = '\0';
        return false;
    }

    char last[512] = {0};
    if (mos_svc_settings_get("reader.path", last, sizeof(last)) && last[0] &&
        access(last, F_OK) == 0) {
        open_book(last);
        if (s_reading) return true;
    }
    if (mos_reader_is_open()) mos_reader_close();
    library_scan();
    library_show();
    return true;
}

bool mos_shell_reader_back(void) {
    if (!s_page) return false;
    if (s_field) {
        if (s_reading && lv_textarea_get_text(s_field)[0]) {
            mos_ui_toast("Save or Cancel to leave this note");
            return true;
        }
        close_menu_now();
        mos_display_request_transition();
        return true;
    }
    if (s_hl_view) { highlights_back_cb(NULL); return true; }
    if (s_selection.active) {
        selection_clear(true);
        return true;
    }
    if (s_menu) {
        close_menu_now();
        mos_display_request_transition();
        return true;
    }
    if (s_reading) {
        mos_reader_save_progress();
        selection_clear(false);
        mos_reader_close();
        s_reading = false;
        s_path[0] = '\0';
        library_scan();
        library_show();
        return true;
    }
    return false;
}

// HOME is shared by the red navigation key and centre cover key.
// Return false only when the shell should perform its usual Home action.
bool mos_shell_reader_home_key(void) {
    if (!s_page) return false;
    if (s_field || s_hl_view) return mos_shell_reader_back();
    if (!s_reading) return false;
    if (s_menu) {
        close_menu_now();
        return mos_shell_reader_back();
    }
    selection_clear(true);
    menu_build();
    return true;
}

bool mos_shell_reader_visible(void) { return s_page != NULL; }

/* The bottom keys and a sideways swipe turn pages while a page is showing
 * (no menu, word popup, highlights list or phrase drag). */
bool mos_shell_reader_can_turn(void) {
    return s_page && s_reading && s_image && !s_menu && !s_selection.active && !s_hl_view &&
           !s_drag_phrase;
}

bool mos_shell_reader_turn(bool next) {
    if (!mos_shell_reader_can_turn()) return false;
    turn_page(next);
    return true;
}
bool mos_shell_reader_is_reading(void) { return s_page != NULL && s_reading && s_path[0] != '\0'; }

void mos_shell_reader_close(void) {
    if (!s_page) return;
    close_menu_now();
    selection_clear(false);
    mos_reader_close();
    s_reading = false;
    s_path[0] = '\0';
    s_follow = false;
    follow_reset();
    if (s_follow_timer) { lv_timer_delete(s_follow_timer); s_follow_timer = NULL; }
    if (s_layout_timer) { lv_timer_delete(s_layout_timer); s_layout_timer = NULL; }
    s_long_press_consumed = false;
    covers_stop();
    s_hl_view = NULL;
    if (s_font_timer) { lv_timer_delete(s_font_timer); s_font_timer = NULL; }
    heap_caps_free(s_vectors);
    s_vectors = NULL;
    s_vector_count = 0;
    free(s_books);
    s_books = NULL;
    s_book_count = 0;
    s_page = s_library = s_layer = s_image = s_footer = s_menu = NULL;
    lv_image_cache_drop(&s_dsc);
    s_dsc = (lv_image_dsc_t){0};
}

#ifdef MOS_READER_AUTOTEST
/* Emulator only. Use a fresh FAT image for each run. */
static const uint8_t fixture[] = {
#include "reader_fixture.inc"
};

static uint32_t page_hash(void) {
    mos_reader_page_t page;
    if (!mos_reader_page(&page)) return 0;
    uint32_t hash = 2166136261u;
    int ink = 0;
    for (int i = 0; i < page.width * page.height; ++i) {
        ink += page.pixels[i] < 128;
        hash = (hash ^ page.pixels[i]) * 16777619u;
    }
    return ink > 100 ? hash : 0;
}

static bool test_root_cover(void) {
    static const uint8_t root_fixture[] = {
#include "reader_root_fixture.inc"
    };
    const char* path = "/sdcard/Loose Book - Author.epub";
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    size_t n = fwrite(root_fixture, 1, sizeof(root_fixture), f);
    if (fclose(f) || n != sizeof(root_fixture)) return false;
    if (!mos_shell_open_app("reader")) return false;
    if (s_reading) mos_shell_reader_back();
    if (s_book_count != 1 || strcmp(s_books[0].path, path)) return false;
    for (int attempt = 0; attempt < 100 && s_cover_timer; ++attempt) {
        covers_poll(s_cover_timer);
        if (s_cover_timer) vTaskDelay(pdMS_TO_TICKS(20));
    }
    const lv_image_dsc_t* art = &s_covers[0];
    if (s_cover_timer || !art->data_size || art->data[MOS_COVER_W*120+30] != 0 ||
        art->data[MOS_COVER_W*120+150] != 255 ||
        strcmp(lv_label_get_text(s_names[0]), "Root novel") ||
        strcmp(s_books[0].author, "Test author")) return false;
    ESP_LOGI("mos.reader.test", "root_epub_jpeg=PASS");
    mos_shell_home();
    return true;
}

static bool test_book(const char* path) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    size_t written = fwrite(fixture, 1, sizeof(fixture), f);
    if (fclose(f) || written != sizeof(fixture)) return false;
    if (!mos_shell_open_app("reader")) return false;
    if (s_reading) mos_shell_reader_back();
    int idx = 0;
    while (idx < s_book_count && strcasecmp(s_books[idx].path, path)) ++idx;
    ESP_LOGI("mos.reader.test", "scan count=%d idx=%d", s_book_count, idx);
    if (idx == s_book_count) return false;
    s_lib_page = idx / R_ROWS;
    library_show();
    lv_obj_t* heading = lv_obj_get_child(s_library, 0);
    if (!heading || strcmp(lv_label_get_text(heading), MOS_READER_NAME) != 0) return false;
    for (int attempt = 0; attempt < 100 && s_cover_timer; ++attempt) {
        covers_poll(s_cover_timer);
        if (s_cover_timer) vTaskDelay(pdMS_TO_TICKS(20));
    }
    const lv_image_dsc_t* art = &s_covers[idx % R_ROWS];
    if (s_cover_timer || !art->data_size || art->data[MOS_COVER_W*120+30] != 0 ||
        art->data[MOS_COVER_W*120+150] != 255) return false;
    ESP_LOGI("mos.reader.test", "cover_grid=PASS");
    lv_obj_t* row = s_tiles[idx % R_ROWS];
    if (!row) return false;
    lv_obj_send_event(row, LV_EVENT_CLICKED, NULL);
    if (!s_reading || strcasecmp(s_path, path) || mos_reader_chapter_count() != 99) return false;
    if (!mos_shell_reader_card_art()) return false;
    ESP_LOGI("mos.reader.test", "resume_art=PASS");
    menu_build();
    if (!s_menu || !mos_shell_reader_back() || s_menu) return false;
    static mos_reading_context_t context;
    memset(&context, 0, sizeof(context));
    context.struct_size = sizeof(context);
    context.version = MOS_READING_CONTEXT_VERSION;
    if (mos_reading_context_copy(&context, sizeof(context)) != MOS_OK ||
        !(context.flags & MOS_READING_CTX_ACTIVE) ||
        context.chapter_index != mos_reader_chapter_index() ||
        strcmp(context.title, mos_reader_title()) != 0) return false;
    const uint32_t context_revision = context.revision;
    uint32_t first = page_hash();
    ESP_LOGI("mos.reader.test", "first=%u", (unsigned)first);
    if (!first || !turn_page(true) || mos_reader_chapter_index() != 1) return false;
    context.struct_size = sizeof(context);
    context.version = MOS_READING_CONTEXT_VERSION;
    if (mos_reading_context_copy(&context, sizeof(context)) != MOS_OK ||
        context.chapter_index != 1 || context.revision == context_revision) return false;
    ESP_LOGI("mos.reader.test", "reading_context=PASS chapter=%d", context.chapter_index);
    uint32_t second = page_hash();
    ESP_LOGI("mos.reader.test", "second=%u", (unsigned)second);
    if (!second || first == second || !turn_page(false) || page_hash() != first) return false;
    if (!turn_page(true) || !turn_page(true)) return false;
    uint32_t third = page_hash();
    ESP_LOGI("mos.reader.test", "third=%u", (unsigned)third);
    if (!third || third == second || !mos_reader_save_progress()) return false;
    change_typography(18, 1);
    uint32_t small = page_hash();
    int small_width = lv_font_get_glyph_width(&s_reading_font, 'a', 0);
    change_typography(36, 1);
    uint32_t large = page_hash();
    int large_width = lv_font_get_glyph_width(&s_reading_font, 'a', 0);
    if (!small || !large || small == large || large_width <= small_width) return false;
    change_layout(64, 0, 48);
    if (s_font_size != 64 || mos_reader_viewport_width() != 588 || !page_hash()) return false;
    change_layout(48, 1, 8);
    if (s_font_size != 48 || mos_reader_viewport_width() != 668 || !page_hash()) return false;
    uint32_t serif = 0;
    for (int face = 2; face <= 3; ++face) {
        for (int i = 0; i < SIZE_COUNT; ++i) {
            change_layout(s_sizes[i], face, 24);
            uint32_t ink = page_hash();
            if (!ink || s_typeface != face || s_font_size != s_sizes[i]) return false;
            if (s_sizes[i] == 30) {
                if (face == 2) serif = ink;
                else if (ink == serif || ink == third) return false;
            }
        }
    }
    ESP_LOGI("mos.reader.test", "noto_faces=PASS sizes=%d", SIZE_COUNT);
    change_layout(30, 0, 24);
    if (page_hash() != third) return false;
    ESP_LOGI("mos.reader.test", "typeface and size passed widths=%d/%d", small_width, large_width);
    extern bool mos_display_test_wake(void);
    if (!mos_display_test_wake() || !s_reading || page_hash() != third) return false;
    ESP_LOGI("mos.reader.test", "wake input and page retention passed");
    mos_shell_home();
    mos_shell_home();
    if (mos_shell_mode() != MOS_UI_HOME) return false;
    if (!mos_shell_open_app("reader") || !s_reading || page_hash() != third) return false;
    /* P1-05: failed handler launch and cancellation return the same book/page
     * through the explicit suspend/close/restore seam (no LVGL pointers kept). */
    {
        static mos_reading_context_t before;
    memset(&before, 0, sizeof(before));
        before.struct_size = (uint32_t)sizeof(before);
        before.version = MOS_READING_CONTEXT_VERSION;
        if (mos_reading_context_copy(&before, sizeof(before)) != MOS_OK ||
            (before.flags & MOS_READING_CTX_ACTIVE) == 0) return false;
        const int want_chapter = (before.flags & MOS_READING_CTX_HAS_CHAPTER)
                                     ? before.chapter_index : -1;
        const int want_page = (before.flags & MOS_READING_CTX_HAS_PAGE)
                                  ? before.page : -1;
        const uint32_t want_hash = third;
        if (page_hash() != want_hash) return false;
        static mos_intent_t flash;
    memset(&flash, 0, sizeof(flash));
        flash.struct_size = (uint32_t)sizeof(flash);
        flash.version = MOS_INTENT_VERSION;
        flash.action = MOS_INTENT_CREATE_FLASHCARD;
        flash.chapter_index = -1;
        flash.page = -1;
        snprintf(flash.word, sizeof(flash.word), "Ephemeral");
        snprintf(flash.definition, sizeof(flash.definition),
                 "Lasting for a very short time.");
        snprintf(flash.deck, sizeof(flash.deck), "GRE");

        uint32_t req_id = 0;
        if (mos_intents_submit_native("reader", &flash, (uint32_t)sizeof(flash),
                                      &req_id) != MOS_OK || req_id == 0) return false;
        if (!mos_shell_reader_intent_suspend()) return false;
        mos_shell_reader_close();
        if (mos_intents_finish_native(req_id, MOS_INTENT_OUTCOME_CANCELLED) != MOS_OK)
            return false;
        if (!mos_shell_reader_open() || !s_reading || page_hash() != want_hash)
            return false;
        static mos_reading_context_t restored;
    memset(&restored, 0, sizeof(restored));
        restored.struct_size = (uint32_t)sizeof(restored);
        restored.version = MOS_READING_CONTEXT_VERSION;
        if (mos_reading_context_copy(&restored, sizeof(restored)) != MOS_OK ||
            (restored.flags & MOS_READING_CTX_ACTIVE) == 0) return false;
        if (want_chapter >= 0 &&
            (!(restored.flags & MOS_READING_CTX_HAS_CHAPTER) ||
             restored.chapter_index != want_chapter)) return false;
        if (want_page >= 1 &&
            (!(restored.flags & MOS_READING_CTX_HAS_PAGE) ||
             restored.page != want_page)) return false;

        /* Failed handler launch path: dispatch either reports unavailable or
         * routes and the shell launch ack fails; active state is terminal. */
        req_id = 0;
        if (mos_intents_submit_native("reader", &flash, (uint32_t)sizeof(flash),
                                      &req_id) != MOS_OK || req_id == 0) return false;
        if (!mos_shell_reader_intent_suspend()) return false;
        mos_shell_reader_close();
        static mos_intent_dispatch_t dispatch;
    memset(&dispatch, 0, sizeof(dispatch));
        dispatch.struct_size = (uint32_t)sizeof(dispatch);
        dispatch.version = MOS_INTENT_DISPATCH_VERSION;
        if (mos_intents_dispatch(&dispatch, (uint32_t)sizeof(dispatch), false) != MOS_OK ||
            dispatch.request_id != req_id) return false;
        if (dispatch.dispatch) mos_intents_route_ack(req_id, false);
        if (mos_intents_active_request_id() != 0) return false;
        mos_intent_result_t result = {0};
        result.struct_size = (uint32_t)sizeof(result);
        result.version = MOS_INTENT_VERSION;
        if (mos_intents_status_app("reader", &result, (uint32_t)sizeof(result)) != MOS_OK ||
            result.request_id != req_id || result.state != MOS_INTENT_STATE_DONE)
            return false;
        if (!mos_shell_reader_open() || !s_reading || page_hash() != want_hash)
            return false;
        ESP_LOGI("mos.reader.test",
                 "intent restore passed chapter=%d page=%d outcome=%u",
                 want_chapter, want_page, (unsigned)result.outcome);
    }
    lv_refr_now(NULL);
    mos_hal_fb_t* fb = mos_hal_framebuffer();
    if (!fb || !fb->bits || fb->format != MOS_HAL_FMT_I1) return false;
    int ink = 0;
    for (int y = 160; y < 960; ++y) {
        for (int x = 8; x < 76; ++x) ink += fb->bits[y * fb->stride + x] != 0xff;
    }
    ESP_LOGI("mos.reader.test", "framebuffer ink bytes=%d", ink);
    if (ink < 500 || ink > 50000) return false;
    ESP_LOGI("mos.reader.test", "library, ink, next, previous, resume passed: %s", path);
    return true;
}

static bool vocab_test_book(void) {
    /* 1. Bounded chapter/quote seek success, failure and restoration. */
    const char* fixture_path = "/sdcard/metalio/e-ink/books/mos99.epub";
    open_book(fixture_path);
    if (!s_reading) return false;
    if (mos_reader_seek(0, -1, NULL) != MOS_READER_SEEK_OK) return false;
    apply_page();
    static mos_reading_context_t before;
    memset(&before, 0, sizeof(before));
    before.struct_size = (uint32_t)sizeof(before);
    before.version = MOS_READING_CONTEXT_VERSION;
    if (mos_reading_context_copy(&before, sizeof(before)) != MOS_OK ||
        (before.flags & MOS_READING_CTX_ACTIVE) == 0) return false;
    const int orig_ch = (before.flags & MOS_READING_CTX_HAS_CHAPTER) ? before.chapter_index : 0;
    const int orig_pg = (before.flags & MOS_READING_CTX_HAS_PAGE) ? before.page : 1;
    const uint32_t orig_hash = page_hash();
    if (!orig_hash) return false;

    if (mos_reader_seek(999, -1, NULL) != MOS_READER_SEEK_OUT_OF_RANGE ||
        page_hash() != orig_hash || mos_reader_chapter_index() != orig_ch) return false;
    if (mos_reader_seek(-1, -1, "zzzz-not-present-999") != MOS_READER_SEEK_NOT_FOUND ||
        page_hash() != orig_hash || mos_reader_chapter_index() != orig_ch) return false;
    if (mos_reader_seek(1, -1, "Section 1") != MOS_READER_SEEK_AMBIGUOUS ||
        page_hash() != orig_hash || mos_reader_chapter_index() != orig_ch) return false;
    if (mos_reader_seek(1, -1, "Section 1, paragraph 1.") != MOS_READER_SEEK_OK)
        return false;
    apply_page();
    if (mos_reader_chapter_index() != 1 || !page_hash()) return false;
    if (mos_reader_seek(orig_ch, orig_pg, NULL) != MOS_READER_SEEK_OK) return false;
    apply_page();
    if (page_hash() != orig_hash) return false;
    ESP_LOGI("mos.reader.test", "seek chapter/quote PASS chapter=%d page=%d", orig_ch, orig_pg);

    /* 2. Actual text selection, seed popup, dismiss same page/context. */
    const char* vocab_path = "/sdcard/metalio/e-ink/books/mosvocab.txt";
    static const char vocab_text[] = "dog cat dog\n";
    FILE* f = fopen(vocab_path, "wb");
    if (!f) return false;
    const size_t wn = fwrite(vocab_text, 1, sizeof(vocab_text) - 1, f);
    if (fclose(f) || wn != sizeof(vocab_text) - 1) return false;
    open_book(vocab_path);
    if (!s_reading) return false;
    mos_reader_page_t pg;
    if (!mos_reader_page(&pg) || !page_hash()) return false;
    bool found = false;
    static mos_reader_selection_t sel;
    int hit_x = 0, hit_y = 0;
    for (int y = 0; y < pg.height && !found; y += 4) {
        for (int x = 0; x < pg.width; x += 4) {
            if (mos_reader_select_word_at(x, y, &sel) && strcasecmp(sel.word, "dog") == 0) {
                hit_x = sel.rects[0].x + sel.rects[0].w / 2;
                hit_y = sel.rects[0].y + sel.rects[0].h / 2;
                found = true;
                break;
            }
        }
    }
    if (!found || sel.rect_count == 0 || sel.rects[0].w <= 0 || sel.rects[0].h <= 0) return false;
    const uint32_t vocab_hash = page_hash();
    static mos_reading_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.version = MOS_READING_CONTEXT_VERSION;
    if (mos_reading_context_copy(&ctx, sizeof(ctx)) != MOS_OK ||
        (ctx.flags & MOS_READING_CTX_ACTIVE) == 0) return false;
    const int vocab_ch = (ctx.flags & MOS_READING_CTX_HAS_CHAPTER) ? ctx.chapter_index : 0;
    const int vocab_pg = (ctx.flags & MOS_READING_CTX_HAS_PAGE) ? ctx.page : 1;

    if (!select_word(hit_x, hit_y, true) || !s_tentative || !s_sel_layer || s_sel_card ||
        !s_passage_valid || s_selection.definition[0] || s_menu) return false;
    lv_obj_t* backdrop = s_sel_layer;
    bool moved = false;
    for (int x = 0; x < pg.width && !moved; x += 4) {
        if (!mos_reader_select_word_at(x, hit_y, &sel) || !sel.rect_count ||
            !sel.word[0] || !strcasecmp(sel.word, "dog")) continue;
        retarget_selection(sel.rects[0].x + sel.rects[0].w / 2, hit_y);
        moved = true;
    }
    if (!moved || !s_tentative || s_sel_layer != backdrop || strcmp(selection_text(), "cat"))
        return false;
    retarget_selection(hit_x, hit_y);
    if (!s_tentative || s_sel_layer != backdrop || strcmp(selection_text(), "dog")) return false;
    ESP_LOGI("mos.reader.test", "tap_retarget=PASS");
    lv_obj_send_event(lv_obj_get_child(s_sel_layer, 0), LV_EVENT_CLICKED, NULL);
    if (s_selection.active || s_sel_layer || page_hash() != vocab_hash) return false;
    if (!select_word(hit_x, hit_y, true)) return false;
    lv_obj_send_event(s_sel_layer, LV_EVENT_PRESSED, NULL);
    lv_obj_send_event(s_sel_layer, LV_EVENT_LONG_PRESSED, NULL);
    if (!s_hold_actions) return false;
    // The real release defers this until after LVGL returns.
    s_tentative = false;
    vocab_finalize_popup();
    if (!s_sel_card) return false;
    ESP_LOGI("mos.reader.test", "tap_resume_hold=PASS");
    if (!s_selection.active || strcmp(s_selection.selection.word, "dog") != 0 ||
        !s_selection.can_flashcard || s_selection.definition[0] == '\0' ||
        !s_sel_layer) return false;
    if (mos_reading_context_copy(&ctx, sizeof(ctx)) != MOS_OK ||
        !(ctx.flags & MOS_READING_CTX_ACTIVE) || !(ctx.flags & MOS_READING_CTX_HAS_QUOTE) ||
        strcmp(ctx.quote, "dog") != 0) return false;
    char note_a[201], note_b[201];
    if (!save_note("First thought", note_a, sizeof(note_a)) ||
        !save_note("Second thought", note_b, sizeof(note_b)) || !strcmp(note_a, note_b)) return false;
    ESP_LOGI("mos.reader.test", "distinct_notes=PASS");
    editor_show(false);
    if (!s_field || !mos_shell_reader_back() || !s_selection.active) return false;
    vocab_highlight(false);
    highlights_show();
    if (s_hl_count != 1 || strcmp(s_hl_quote[0], "dog")) return false;
    highlights_back_cb(NULL);
    close_menu_now();
    vocab_select_at(hit_x, hit_y);
    vocab_remove_highlight();
    highlights_show();
    if (s_hl_count != 0) return false;
    highlights_back_cb(NULL);
    close_menu_now();
    ESP_LOGI("mos.reader.test", "highlight_roundtrip=PASS");
    /* Dismiss restores the same raster and reading context, clearing quote. */
    selection_clear(true);
    mos_display_request_transition();
    if (page_hash() != vocab_hash || s_selection.active || s_sel_layer) return false;
    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.version = MOS_READING_CONTEXT_VERSION;
    if (mos_reading_context_copy(&ctx, sizeof(ctx)) != MOS_OK ||
        !(ctx.flags & MOS_READING_CTX_ACTIVE) ||
        (ctx.flags & MOS_READING_CTX_HAS_QUOTE) ||
        ((int)((ctx.flags & MOS_READING_CTX_HAS_CHAPTER) ? ctx.chapter_index : 0) != vocab_ch) ||
        ((int)((ctx.flags & MOS_READING_CTX_HAS_PAGE) ? ctx.page : 1) != vocab_pg))
        return false;

    /* 3. Make flashcard submits typed draft; missing/failed handler returns
     * to the same page and restores the captured selection + quote. */
    vocab_select_at(hit_x, hit_y);
    if (!s_selection.active || !s_selection.can_flashcard) return false;
    vocab_make_flashcard();
    if (mos_intents_active_request_id() == 0) return false;
    if (!mos_shell_reader_intent_suspend()) return false;
    mos_shell_reader_close();
    static mos_intent_dispatch_t dispatch;
    memset(&dispatch, 0, sizeof(dispatch));
    dispatch.struct_size = (uint32_t)sizeof(dispatch);
    dispatch.version = MOS_INTENT_DISPATCH_VERSION;
    if (mos_intents_dispatch(&dispatch, (uint32_t)sizeof(dispatch), false) != MOS_OK) return false;
    if (dispatch.dispatch) {
        if (dispatch.action != MOS_INTENT_CREATE_FLASHCARD ||
            strcmp(dispatch.intent.word, "dog") != 0 ||
            dispatch.intent.definition[0] == '\0' ||
            strcmp(dispatch.intent.deck, "Vocabulary") != 0 ||
            !(dispatch.intent.flags & MOS_INTENT_FLAG_HAS_SOURCE) ||
            !(dispatch.intent.source.flags & MOS_READING_CTX_HAS_QUOTE) ||
            strcmp(dispatch.intent.source.quote, "dog") != 0) return false;
        mos_intents_route_ack(dispatch.request_id, false);
    }
    if (mos_intents_active_request_id() != 0) return false;
    if (!mos_shell_reader_open() || !s_reading || page_hash() != vocab_hash) return false;
    if (!s_selection.active || strcmp(s_selection.selection.word, "dog") != 0 ||
        !s_selection.can_flashcard || !s_sel_layer) return false;
    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.version = MOS_READING_CONTEXT_VERSION;
    if (mos_reading_context_copy(&ctx, sizeof(ctx)) != MOS_OK ||
        !(ctx.flags & MOS_READING_CTX_ACTIVE) || !(ctx.flags & MOS_READING_CTX_HAS_QUOTE) ||
        strcmp(ctx.quote, "dog") != 0) return false;
    selection_clear(true);

    /* 4. Explicit navigation abandons Reader return and cancels a queued
     * native request; Home stays Home, and a later open-book request is not
     * overridden by the stale return snapshot. */
    vocab_select_at(hit_x, hit_y);
    if (!s_selection.active) return false;
    vocab_make_flashcard();
    if (mos_intents_active_request_id() == 0) return false;
    if (!mos_shell_reader_intent_suspend()) return false;
    mos_shell_home();
    if (mos_shell_mode() != MOS_UI_HOME || mos_shell_reader_visible()) return false;
    if (mos_intents_active_request_id() != 0) return false;
    if (s_return_pending || s_return_valid || s_return_has_selection) return false;
    ESP_LOGI("mos.reader.test", "explicit home cancels queued intent and return PASS");

    if (!mos_shell_reader_request_open(fixture_path, 1, "Section 1, paragraph 1."))
        return false;
    if (!mos_shell_open_app("reader") || mos_shell_mode() != MOS_UI_APP || !s_reading ||
        s_selection.active || mos_reader_chapter_index() != 1)
        return false;
    ESP_LOGI("mos.reader.test", "open-book after discard uses request location PASS");

    /* Settings explicit navigation must not restore Reader afterward. */
    if (!mos_shell_reader_intent_suspend()) return false;
    mos_shell_show_settings();
    if (mos_shell_mode() != MOS_UI_SETTINGS || mos_shell_reader_visible() ||
        s_return_pending || s_return_valid || s_return_has_selection)
        return false;
    mos_shell_home();
    if (mos_shell_mode() != MOS_UI_HOME || mos_shell_reader_visible()) return false;
    ESP_LOGI("mos.reader.test", "explicit settings home pass");

    /* 5. Actual engine hyphenation join/boundary: a long word split across
     * rendered lines must return one complete word and highlight both visible
     * fragments from either fragment. */
    const char* join_path = "/sdcard/metalio/e-ink/books/mosjoin.txt";
    static const char join_text[] =
        "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz"
        "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz\n";
    FILE* jf = fopen(join_path, "wb");
    if (!jf) return false;
    const size_t jn = fwrite(join_text, 1, sizeof(join_text) - 1, jf);
    if (fclose(jf) || jn != sizeof(join_text) - 1) return false;
    if (!mos_shell_reader_request_open(join_path, 0, NULL)) return false;
    if (!mos_shell_open_app("reader") || !s_reading) return false;
    mos_reader_page_t jpg;
    if (!mos_reader_page(&jpg) || !page_hash()) return false;
    bool join_found = false;
    static mos_reader_selection_t join_sel;
    memset(&join_sel, 0, sizeof(join_sel));
    for (int y = 0; y < jpg.height && !join_found; y += 4) {
        for (int x = 0; x < jpg.width; x += 4) {
            if (mos_reader_select_word_at(x, y, &join_sel) &&
                strlen(join_sel.word) >= 80 && join_sel.rect_count >= 2 &&
                !join_sel.incomplete && !join_sel.truncated) {
                join_found = true;
                break;
            }
        }
    }
    if (!join_found) return false;
    for (int r = 0; r < join_sel.rect_count; ++r) {
        const mos_reader_selection_rect_t* rr = &join_sel.rects[r];
        static mos_reader_selection_t again;
        memset(&again, 0, sizeof(again));
        bool hit = mos_reader_select_word_at(rr->x + rr->w / 2, rr->y + rr->h / 2, &again);
        if (!hit) hit = mos_reader_select_word_at(rr->x + 1, rr->y + rr->h / 2, &again);
        if (!hit || strcmp(again.word, join_sel.word) != 0 ||
            again.rect_count < 2 || again.incomplete || again.truncated)
            return false;
    }
    if (!mos_shell_reader_home_key() || !s_menu || !s_reading) return false;
    lv_obj_send_event(lv_obj_get_child(s_menu, -1), LV_EVENT_CLICKED, NULL);
    if (s_menu || !s_reading) return false;
    if (!mos_shell_reader_home_key() || !s_menu || !mos_shell_reader_home_key() ||
        !s_library || s_reading || s_menu || mos_shell_reader_home_key()) return false;
    mos_shell_home();
    ESP_LOGI("mos.reader.test", "red_key_sequence=PASS");
    ESP_LOGI("mos.reader.test", "hyphen join PASS word_len=%u rects=%u",
             (unsigned)strlen(join_sel.word), (unsigned)join_sel.rect_count);
    ESP_LOGI("mos.reader.test", "vocab select/popup/flashcard return PASS word=dog hash=%u",
             (unsigned)vocab_hash);
    return true;
}

void mos_shell_reader_autotest(void) {
    static bool done;
    if (done || lv_tick_get() < 8000) return;
    done = true;
    mkdir("/sdcard/metalio/e-ink/books", 0777);
    mkdir("/sdcard/metalio/e-ink/books/sub", 0777);
    bool ok = test_book("/sdcard/metalio/e-ink/books/mos99.epub") &&
              test_book("/sdcard/metalio/e-ink/books/sub/mos99.epub") &&
              vocab_test_book() && test_root_cover();
    ESP_LOGI("mos.reader.test", "reader_suite=%s err=%s", ok ? "PASS" : "FAIL", mos_reader_error());
}
#endif

#ifdef MOS_READER_FLASHCARDS_AUTOTEST
#include "reader_flashcards_autotest.inc"
#endif
