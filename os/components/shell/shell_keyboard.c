/*
 * shell_keyboard.c — the one on-screen keyboard every mOS screen uses.
 *
 * Apps get it through show_keyboard(); the Wi-Fi and Web screens create it
 * directly. Keys are sized for fingers on the 684 px (about 59 mm) wide panel:
 * at most ten keys a row, four rows, no cursor-arrow keys. Four pages: lower,
 * upper (one letter, then back to lower), digits and common symbols, and the
 * remaining ASCII symbols so a Wi-Fi password can use any of them.
 *
 * Every row is 20 width units wide, so a letter key is the same width on
 * every row. Keys ✓ (submit), ⌨ (hide), ↵ and ⌫ keep the stock LVGL
 * behaviour: the bound text area gets LV_EVENT_READY / LV_EVENT_CANCEL.
 */
#include <string.h>

#include "shell_internal.h"

#if LV_USE_KEYBOARD

#define KB_TO_UPPER "ABC"
#define KB_TO_LOWER "abc"
#define KB_TO_DIGIT "123"
#define KB_TO_MORE  "#+="

#define W2 2
#define W3 3
#define MODE_KEY (W3 | LV_BUTTONMATRIX_CTRL_NO_REPEAT)
#define WIDE_KEY (W3 | LV_BUTTONMATRIX_CTRL_NO_REPEAT)

/* Bottom row, shared by all pages except for its first key. */
#define BOTTOM_ROW(first) first, LV_SYMBOL_KEYBOARD, ",", " ", ".", LV_SYMBOL_NEW_LINE, LV_SYMBOL_OK, ""
#define BOTTOM_CTRL MODE_KEY, W2 | LV_BUTTONMATRIX_CTRL_NO_REPEAT, W2, 6, W2, W2 | LV_BUTTONMATRIX_CTRL_NO_REPEAT, WIDE_KEY

static const char* const k_lower[] = {
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
    "a", "s", "d", "f", "g", "h", "j", "k", "l", "\n",
    KB_TO_UPPER, "z", "x", "c", "v", "b", "n", "m", LV_SYMBOL_BACKSPACE, "\n",
    BOTTOM_ROW(KB_TO_DIGIT)};

static const char* const k_upper[] = {
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
    "A", "S", "D", "F", "G", "H", "J", "K", "L", "\n",
    KB_TO_LOWER, "Z", "X", "C", "V", "B", "N", "M", LV_SYMBOL_BACKSPACE, "\n",
    BOTTOM_ROW(KB_TO_DIGIT)};

static const char* const k_digits[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    "-", "/", ":", ";", "(", ")", "$", "&", "@", "\"", "\n",
    KB_TO_MORE, "?", "!", "'", "_", "*", "+", "=", LV_SYMBOL_BACKSPACE, "\n",
    BOTTOM_ROW(KB_TO_LOWER)};

static const char* const k_more[] = {
    "[", "]", "{", "}", "#", "%", "^", "~", "<", ">", "\n",
    "\\", "|", "`", "+", "=", "-", "/", "\"", "@", "&", "\n",
    KB_TO_DIGIT, "?", "!", "'", ":", ";", "_", "*", LV_SYMBOL_BACKSPACE, "\n",
    BOTTOM_ROW(KB_TO_LOWER)};

/* Row 2 of the letter pages has nine keys: the outer two take the half-key
 * indent, so every letter keeps the width of the top row. */
static const lv_buttonmatrix_ctrl_t k_letters_ctrl[] = {
    W2, W2, W2, W2, W2, W2, W2, W2, W2, W2,
    W3, W2, W2, W2, W2, W2, W2, W2, W3,
    MODE_KEY, W2, W2, W2, W2, W2, W2, W2, WIDE_KEY,
    BOTTOM_CTRL};

static const lv_buttonmatrix_ctrl_t k_symbols_ctrl[] = {
    W2, W2, W2, W2, W2, W2, W2, W2, W2, W2,
    W2, W2, W2, W2, W2, W2, W2, W2, W2, W2,
    MODE_KEY, W2, W2, W2, W2, W2, W2, W2, WIDE_KEY,
    BOTTOM_CTRL};

/* The key just typed stays inverted until typing pauses. A pressed-state
 * style never reaches the panel: the display holds the first 180 ms of a touch
 * (TAP_COALESCE_US) so a tap costs one refresh, and a typing tap is shorter.
 * Marking the typed key instead lands in that same refresh as the new letter;
 * one more refresh clears it after KB_LIT_MS without a key. */
#define KB_LIT_MS 500
static lv_obj_t* s_lit_kb;
static uint32_t s_lit_id = LV_BUTTONMATRIX_BUTTON_NONE;
static lv_timer_t* s_lit_timer;

static void lit_clear_cb(lv_timer_t* t) {
    (void)t;
    s_lit_timer = NULL;
    if (s_lit_kb) lv_obj_invalidate(s_lit_kb);
    s_lit_id = LV_BUTTONMATRIX_BUTTON_NONE;
}

static void lit_set(lv_obj_t* kb, uint32_t id) {
    if (s_lit_kb && s_lit_kb != kb) lv_obj_invalidate(s_lit_kb);
    s_lit_kb = kb;
    s_lit_id = id;
    lv_obj_invalidate(kb);
    if (s_lit_timer) {
        lv_timer_reset(s_lit_timer);
    } else {
        s_lit_timer = lv_timer_create(lit_clear_cb, KB_LIT_MS, NULL);
        lv_timer_set_repeat_count(s_lit_timer, 1);
    }
}

static void keyboard_draw_cb(lv_event_t* e) {
    lv_obj_t* kb = lv_event_get_current_target(e);
    if (kb != s_lit_kb || s_lit_id == LV_BUTTONMATRIX_BUTTON_NONE) return;
    lv_draw_task_t* t = lv_event_get_draw_task(e);
    const lv_draw_dsc_base_t* base = lv_draw_task_get_draw_dsc(t);
    if (!base || base->part != LV_PART_ITEMS || base->id1 != s_lit_id) return;
    if (lv_draw_task_get_type(t) == LV_DRAW_TASK_TYPE_FILL) {
        lv_draw_fill_dsc_t* fill = lv_draw_task_get_fill_dsc(t);
        if (fill) fill->color = lv_color_black();
    } else if (lv_draw_task_get_type(t) == LV_DRAW_TASK_TYPE_LABEL) {
        lv_draw_label_dsc_t* label = lv_draw_task_get_label_dsc(t);
        if (label) label->color = lv_color_white();
    }
}

static void keyboard_delete_cb(lv_event_t* e) {
    if (lv_event_get_current_target(e) != s_lit_kb) return;
    s_lit_kb = NULL;
    s_lit_id = LV_BUTTONMATRIX_BUTTON_NONE;
    if (s_lit_timer) {
        lv_timer_delete(s_lit_timer);
        s_lit_timer = NULL;
    }
}

bool mos_keyboard_lit_key(const lv_obj_t* kb, uint32_t* id) {
    if (kb != s_lit_kb || s_lit_id == LV_BUTTONMATRIX_BUTTON_NONE) return false;
    if (id) *id = s_lit_id;
    return true;
}

static void keyboard_key_cb(lv_event_t* e) {
    lv_obj_t* kb = lv_event_get_current_target(e);
    const uint32_t id = lv_keyboard_get_selected_button(kb);
    if (id == LV_BUTTONMATRIX_BUTTON_NONE) return;
    const char* txt = lv_keyboard_get_button_text(kb, id);
    if (!txt) return;
    lit_set(kb, id);

    if (strcmp(txt, KB_TO_UPPER) == 0) {
        lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_UPPER);
        return;
    }
    if (strcmp(txt, KB_TO_LOWER) == 0) {
        lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
        return;
    }
    if (strcmp(txt, KB_TO_DIGIT) == 0) {
        lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_SPECIAL);
        return;
    }
    if (strcmp(txt, KB_TO_MORE) == 0) {
        lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_USER_1);
        return;
    }

    const bool upper = lv_keyboard_get_mode(kb) == LV_KEYBOARD_MODE_TEXT_UPPER;
    lv_keyboard_def_event_cb(e);
    /* Shift is one-shot, like a phone: one capital, then lower case again. */
    if (upper && txt[0] >= 'A' && txt[0] <= 'Z' && txt[1] == '\0') {
        lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    }
}

static void keyboard_style(lv_obj_t* kb) {
    /* Paper slab at the bottom edge: white, one black hairline on top. */
    lv_obj_set_style_bg_color(kb, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(kb, 1, 0);
    lv_obj_set_style_border_color(kb, lv_color_black(), 0);
    lv_obj_set_style_border_opa(kb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(kb, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_radius(kb, 0, 0);
    /* Gaps between keys are dead to touch: keep them thin. */
    lv_obj_set_style_pad_all(kb, MOS_KB_PAD, 0);
    lv_obj_set_style_pad_row(kb, MOS_KB_PAD, 0);
    lv_obj_set_style_pad_column(kb, MOS_KB_PAD, 0);
    lv_obj_set_style_shadow_width(kb, 0, 0);
    lv_obj_set_style_text_font(kb, mos_font_for_size(28), 0);
    lv_obj_set_style_anim_duration(kb, 0, 0); /* key press has no transition */

    /* Keys: white, 1 px black outline, small radius, no shadow. */
    lv_obj_set_style_bg_color(kb, lv_color_white(), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_border_width(kb, 1, LV_PART_ITEMS);
    lv_obj_set_style_border_color(kb, lv_color_black(), LV_PART_ITEMS);
    lv_obj_set_style_border_opa(kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_radius(kb, 6, LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb, lv_color_black(), LV_PART_ITEMS);
    lv_obj_set_style_text_font(kb, mos_font_for_size(28), LV_PART_ITEMS);
    lv_obj_set_style_anim_duration(kb, 0, LV_PART_ITEMS);

    /* Pressed key inverted (shown when a press is held past the tap window;
     * the typed key is inverted by keyboard_draw_cb either way). */
    lv_obj_set_style_bg_color(kb, lv_color_black(), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(kb, lv_color_white(), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_border_width(kb, 1, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(kb, lv_color_white(), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(kb, lv_color_black(), LV_PART_ITEMS | LV_STATE_CHECKED);

    lv_obj_clear_flag(kb, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t* mos_keyboard_create(lv_obj_t* parent) {
    lv_obj_t* kb = lv_keyboard_create(parent);
    if (!kb) return NULL;
    lv_keyboard_set_popovers(kb, false);
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_TEXT_LOWER, k_lower, k_letters_ctrl);
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_TEXT_UPPER, k_upper, k_letters_ctrl);
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_SPECIAL, k_digits, k_symbols_ctrl);
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_USER_1, k_more, k_symbols_ctrl);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    /* Our handler switches pages and forwards everything else to LVGL's. */
    lv_obj_remove_event_cb(kb, lv_keyboard_def_event_cb);
    lv_obj_add_event_cb(kb, keyboard_key_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_flag(kb, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
    lv_obj_add_event_cb(kb, keyboard_draw_cb, LV_EVENT_DRAW_TASK_ADDED, NULL);
    lv_obj_add_event_cb(kb, keyboard_delete_cb, LV_EVENT_DELETE, NULL);
    keyboard_style(kb);
    return kb;
}

#endif /* LV_USE_KEYBOARD */
