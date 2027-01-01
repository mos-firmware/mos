/*
 * Mos shell — public contract (os/interfaces/mos_shell.h), navigation and
 * app switching.
 *
 * Boot order: app_main calls mos_shell_start() after HAL, services and runtime
 * are up. The shell builds LVGL, the chrome, home and settings, then starts the
 * "mos_ui" task. Every LVGL touch after that happens on that task: public
 * functions called from elsewhere post to a small queue and return.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "mos_runtime.h"
#include "mos_intents.h"
#include "mos_firmware.h"
#include "mos_shell.h"
#include "shell_internal.h"
#include "mos_placement.h"

static const char* TAG = "mos_shell";

/* Native Reader intent return seam (shell_reader.c). No LVGL pointers cross
 * this boundary; the snapshot lives in shell_reader.c across reader_close(). */
extern bool mos_shell_reader_intent_suspend(void);
extern bool mos_shell_reader_request_open(const char* path, int chapter_index, const char* quote);
extern bool mos_shell_reader_intent_open_book(const char* path, int chapter_index, const char* quote);
extern bool mos_shell_reader_is_reading(void);
extern void mos_shell_reader_discard_return(void);

/* Provided by the runtime (W2). Weak so the shell links and runs before that
 * hook exists; see the interface note in README.md. */
extern void mos_runtime_set_ui_group(const struct mos_api* api) __attribute__((weak));

typedef enum {
    REQ_TOAST = 0,
    REQ_STATUS,
    REQ_HOME,
    REQ_HOME_RETURN,
    REQ_OPEN,
    REQ_SETTINGS,
    REQ_OVERLAY_SHOW,
    REQ_OVERLAY_HIDE,
    REQ_SYSEVENT,
    REQ_SHADE_SHOW,
    REQ_SHADE_HIDE,
    REQ_NOTIFY,
} req_kind_t;

typedef struct {
    req_kind_t kind;
    char text[160];
    char number[48];
    char note_title[64];
    char note_body[128];
    char app_id[32];
    mos_shell_overlay_t overlay;
    mos_shell_event_t event;
    mos_shell_shade_t shade;
} req_t;

static QueueHandle_t s_queue;
static bool s_started;
static mos_ui_mode_t s_mode = MOS_UI_HOME;
static lv_obj_t* s_app_root;
/* Typed-intent Reader return/route state (declared here because explicit
 * navigation helpers earlier in this file abandon stale returns). */
static bool s_intent_route_active;
static uint32_t s_intent_request_id;
static bool s_intent_restore_reader;
static bool s_intent_navigating; /* dispatch's own open_app_now keeps route */
/* Return-to-origin state for a return-enabled Notes notebook edit: the
 * originating app id comes from the dispatch source_id (no app hardcoding). */
static bool s_intent_return_to_origin;
static char s_intent_return_source[MOS_INTENT_APP_ID_MAX + 1];

/* Recently opened apps, newest first (variant C home row). */
#define MOS_RECENT_MAX 4
static char s_recent[MOS_RECENT_MAX][48];
static int s_recent_count;

static void remember_recent(const char* id) {
    if (!id || !id[0]) return;
    char next[MOS_RECENT_MAX][48];
    int n = 0;
    snprintf(next[n++], sizeof(next[0]), "%s", id);
    for (int i = 0; i < s_recent_count && n < MOS_RECENT_MAX; ++i) {
        if (strcmp(s_recent[i], id) == 0) continue;
        snprintf(next[n++], sizeof(next[0]), "%.47s", s_recent[i]);
    }
    for (int i = 0; i < MOS_RECENT_MAX; ++i) {
        snprintf(s_recent[i], sizeof(s_recent[i]), "%.47s", i < n ? next[i] : "");
    }
    s_recent_count = n;
}

int mos_shell_recent_apps(char ids[][48], int max) {
    int n = 0;
    for (int i = 0; i < s_recent_count && n < max; ++i) {
        if (!s_recent[i][0]) continue;
        snprintf(ids[n], 48, "%.47s", s_recent[i]);
        n++;
    }
    return n;
}

/* ------------------------------------------------------------- app area -- */

lv_obj_t* mos_shell_app_root(void) {
    if (s_app_root) return s_app_root;
    lv_obj_t* scr = mos_ui_screen();
    const int32_t w = (int32_t)lv_display_get_horizontal_resolution(mos_display_get());

    s_app_root = mos_obj(scr);
    lv_obj_set_pos(s_app_root, 0, MOS_SB_H);
    lv_obj_set_size(s_app_root, w, lv_display_get_vertical_resolution(mos_display_get()) - MOS_SB_H);
    lv_obj_add_flag(s_app_root, LV_OBJ_FLAG_HIDDEN);
    return s_app_root;
}

void mos_shell_app_show(void) {
    lv_obj_t* root = mos_shell_app_root();
    lv_obj_clean(root);
    lv_group_t* g = mos_input_app_group();
    if (g) lv_group_remove_all_objs(g);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_HIDDEN);
}

void mos_shell_app_hide(void) {
    mos_shell_web_close();
    mos_camera_close();
    mos_shell_reader_close();
    /* Top-layer dialogs outlive the app root. Drop any unloaded callbacks. */
    mos_ui_dialog_dismiss();
    mos_ui_set_status(NULL);
    if (!s_app_root) return;
    lv_obj_add_flag(s_app_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clean(s_app_root);
    lv_group_t* g = mos_input_app_group();
    if (g) lv_group_remove_all_objs(g);
}

/* ------------------------------------------------------------ navigation -- */

mos_ui_mode_t mos_shell_mode(void) { return s_mode; }
void mos_shell_set_mode(mos_ui_mode_t mode) { s_mode = mode; }
bool mos_shell_app_active(void) { return s_mode == MOS_UI_APP; }

/* Explicit user navigation abandons any pending Reader return: drop the
 * captured return snapshot, forget the active route so completion cannot
 * reopen Reader, and cancel a queued native Reader request before dispatch. */
static void abandon_reader_return(void) {
    s_intent_route_active = false;
    s_intent_restore_reader = false;
    s_intent_request_id = 0;
    s_intent_return_to_origin = false;
    s_intent_return_source[0] = '\0';
    mos_shell_reader_discard_return();
    mos_intents_on_app_released("reader");
}

/* Runs on the UI task (lock held by the caller or by the loop). */
static void home_now_impl(bool explicit_nav) {
    if (mos_shell_overlay_captures_input()) return; /* a call owns the screen */
    if (explicit_nav) abandon_reader_return();
    if (mos_swupdate_visible() && mos_swupdate_close() && mos_swupdate_visible()) return;
    mos_addapp_close();
    mos_wifi_close();
    mos_bluetooth_close();
    mos_transfer_close();
    if (mos_shell_shade_visible()) mos_shell_shade_hide_now();
    /* Home is already visible. Avoid rebuilding the launcher and requesting
     * a full panel refresh for a repeated Home press. */
    if (s_mode == MOS_UI_HOME) {
        if (mos_ui_dialog_active()) {
            mos_ui_dialog_dismiss();
            mos_display_request_transition();
        }
        return;
    }
    if (s_mode == MOS_UI_APP) {
        mos_app_close();
        mos_shell_app_hide();
    } else if (s_app_root) {
        mos_shell_app_hide();
    }
    mos_settings_show(false);
    mos_home_show(true);
    s_mode = MOS_UI_HOME;
}

/* Ordinary handler Back / runtime exit must allow an in-flight intent
 * Save/Cancel return to reopen Reader; explicit Home uses the _explicit path. */
static void home_now(void) { home_now_impl(false); }
static void home_now_explicit(void) { home_now_impl(true); }

static bool open_app_now(const char* id) {
    if (mos_firmware_busy()) {
        mos_ui_toastf("Wait for the firmware operation to finish.");
        return false;
    }
    if (!id || !id[0]) return false;
    if (mos_shell_overlay_captures_input()) return false; /* a call owns the screen */
    if (!s_intent_navigating) abandon_reader_return();
    if (mos_shell_shade_visible()) mos_shell_shade_hide_now();

    if (strcmp(id, "camera") == 0) {
        mos_addapp_close();
        mos_wifi_close();
        mos_bluetooth_close();
        mos_transfer_close();
        if (s_mode == MOS_UI_APP) mos_app_close();
        mos_shell_app_hide();
        mos_home_show(false);
        mos_settings_show(false);
        mos_shell_app_show();
        s_mode = MOS_UI_APP;
        if (!mos_camera_open(id)) {
            mos_shell_app_hide(); s_mode = MOS_UI_HOME; mos_home_show(true);
            return false;
        }
        return true;
    }

    if (strcmp(id, "reader") == 0) {
        mos_addapp_close();
        mos_wifi_close();
        mos_bluetooth_close();
        mos_transfer_close();
        if (s_mode == MOS_UI_APP) mos_app_close();
        mos_shell_app_hide();
        mos_home_show(false);
        mos_settings_show(false);
        mos_shell_app_show();
        s_mode = MOS_UI_APP;
        if (!mos_shell_reader_open()) {
            mos_shell_app_hide(); s_mode = MOS_UI_HOME; mos_home_show(true);
            return false;
        }
        mos_display_request_full();
        return true;
    }

    if (strcmp(id, "web") == 0) {
        mos_addapp_close();
        mos_wifi_close();
        mos_bluetooth_close();
        mos_transfer_close();
        if (s_mode == MOS_UI_APP) mos_app_close();
        mos_shell_app_hide();
        mos_home_show(false);
        mos_settings_show(false);
        mos_shell_app_show();
        s_mode = MOS_UI_APP;
        if (!mos_shell_web_open()) {
            mos_shell_app_hide(); s_mode = MOS_UI_HOME; mos_home_show(true);
            return false;
        }
        mos_display_request_transition();
        return true;
    }

    mos_app_info_t info;
    bool found = false;
    int n = mos_app_count();
    for (int i = 0; i < n; ++i) {
        mos_app_info_t candidate;
        if (mos_app_info(i, &candidate) && strcmp(candidate.id, id) == 0) {
            info = candidate;
            found = true;
            break;
        }
    }
    if (!found) {
        mos_ui_toastf("App not installed: %s", id);
        return false;
    }

    ESP_LOGI(TAG, "open app %s (%s)", info.name, id);
    mos_addapp_close();
    mos_wifi_close();
    mos_bluetooth_close();
    mos_transfer_close();
    if (s_mode == MOS_UI_APP) {
        mos_app_close();
        mos_shell_app_hide();
    }
    mos_home_show(false);
    mos_settings_show(false);
    mos_shell_app_show();
    s_mode = MOS_UI_APP;
    mos_display_request_transition();

    const int rc = mos_app_launch(id);
    if (rc != 0) {
        ESP_LOGW(TAG, "launch %s failed: %d", id, rc);
        mos_shell_app_hide();
        s_mode = MOS_UI_HOME;
        mos_home_show(true);
        mos_ui_toastf("Cannot start %s", info.name);
        return false;
    }
    remember_recent(id);
    return true;
}

static void show_settings_now(void) {
    if (mos_shell_overlay_captures_input()) return; /* a call owns the screen */
    abandon_reader_return();
    mos_addapp_close();
    mos_wifi_close();
    mos_bluetooth_close();
    mos_transfer_close();
    if (mos_shell_shade_visible()) mos_shell_shade_hide_now();
    if (s_mode == MOS_UI_APP) {
        mos_app_close();
        mos_shell_app_hide();
    }
    mos_home_show(false);
    mos_settings_show(true);
    s_mode = MOS_UI_SETTINGS;
    mos_display_request_transition();
}

void mos_shell_back(void) {
    if (mos_shell_overlay_handle_key(MOS_HAL_KEY_BACK)) return;
    if (mos_swupdate_close()) return;
    if (mos_addapp_close()) return;
    if (mos_wifi_close()) return;
    if (mos_bluetooth_close()) return;
    if (mos_transfer_close()) return;
    /* BACK closes a shade before it does anything else. */
    if (mos_shell_shade_visible()) {
        mos_shell_shade_hide_now();
        return;
    }
    if (mos_ui_dialog_active()) {
        mos_ui_dialog_answer(0);
        return;
    }
    if (s_mode == MOS_UI_SETTINGS && mos_settings_back()) return;
    if (s_mode == MOS_UI_APP && mos_shell_reader_visible() && mos_shell_reader_back()) {
        return;
    }
    if (s_mode == MOS_UI_APP || s_mode == MOS_UI_SETTINGS) {
        if (mos_display_on_ui_task() || mos_display_get() == NULL) {
            /* Ordinary handler Back is a return path, not explicit Home. */
            home_now();
        } else if (s_queue) {
            req_t r;
            memset(&r, 0, sizeof(r));
            r.kind = REQ_HOME_RETURN;
            xQueueSend(s_queue, &r, 0);
        }
    }
}

void mos_shell_home(void) {
    if (!s_started) return;
    if (!mos_display_on_ui_task()) {
        if (s_queue) {
            req_t r;
            memset(&r, 0, sizeof(r));
            r.kind = REQ_HOME;
            xQueueSend(s_queue, &r, 0);
        }
        return;
    }
    mos_display_lock();
    home_now_explicit();
    mos_display_unlock();
}

void mos_shell_show_settings(void) {
    if (!s_started) return;
    if (!mos_display_on_ui_task()) {
        if (s_queue) {
            req_t r;
            memset(&r, 0, sizeof(r));
            r.kind = REQ_SETTINGS;
            xQueueSend(s_queue, &r, 0);
        }
        return;
    }
    mos_display_lock();
    show_settings_now();
    mos_display_unlock();
}

/* ------------------------------------------------------------------ queue -- */

static void enqueue(req_kind_t kind, const char* text) {
    if (!s_queue) return;
    req_t r;
    memset(&r, 0, sizeof(r));
    r.kind = kind;
    if (text) snprintf(r.text, sizeof(r.text), "%s", text);
    if (xQueueSend(s_queue, &r, 0) != pdTRUE) {
        ESP_LOGW(TAG, "shell queue full, dropping request %d", (int)kind);
    }
}

static void enqueue_overlay(mos_shell_overlay_t kind, const char* name, const char* number) {
    if (!s_queue) return;
    req_t r;
    memset(&r, 0, sizeof(r));
    r.kind = REQ_OVERLAY_SHOW;
    r.overlay = kind;
    snprintf(r.text, sizeof(r.text), "%s", name ? name : "");
    snprintf(r.number, sizeof(r.number), "%s", number ? number : "");
    if (xQueueSend(s_queue, &r, 0) != pdTRUE) {
        ESP_LOGW(TAG, "shell queue full, dropping overlay %d", (int)kind);
    }
}

static void enqueue_event(mos_shell_event_t kind, const char* payload) {
    if (!s_queue) return;
    req_t r;
    memset(&r, 0, sizeof(r));
    r.kind = REQ_SYSEVENT;
    r.event = kind;
    snprintf(r.text, sizeof(r.text), "%s", payload ? payload : "");
    if (xQueueSend(s_queue, &r, 0) != pdTRUE) {
        ESP_LOGW(TAG, "shell queue full, dropping system event %d", (int)kind);
    }
}

static void enqueue_shade(mos_shell_shade_t kind) {
    if (!s_queue) return;
    req_t r;
    memset(&r, 0, sizeof(r));
    r.kind = kind == MOS_SHELL_SHADE_NONE ? REQ_SHADE_HIDE : REQ_SHADE_SHOW;
    r.shade = kind;
    if (xQueueSend(s_queue, &r, 0) != pdTRUE) {
        ESP_LOGW(TAG, "shell queue full, dropping shade %d", (int)kind);
    }
}

static void enqueue_notify(const char* title, const char* body, const char* app_id) {
    if (!s_queue) return;
    req_t r;
    memset(&r, 0, sizeof(r));
    r.kind = REQ_NOTIFY;
    snprintf(r.note_title, sizeof(r.note_title), "%s", title ? title : "");
    snprintf(r.note_body, sizeof(r.note_body), "%s", body ? body : "");
    snprintf(r.app_id, sizeof(r.app_id), "%s", app_id ? app_id : "");
    if (xQueueSend(s_queue, &r, 0) != pdTRUE) {
        ESP_LOGW(TAG, "shell queue full, dropping notification");
    }
}

/* ------------------------------------------------------------ typed intents */

/* Reopen the native Reader using the explicit snapshot captured before the
 * handler app took the screen (shell_reader.c consumes it in reader_open). */
static bool restore_reader_after_intent(void) {
    if (s_mode == MOS_UI_APP) {
        mos_app_close();
        mos_shell_app_hide();
    }
    mos_addapp_close();
    mos_wifi_close();
    mos_bluetooth_close();
    mos_transfer_close();
    if (mos_shell_shade_visible()) mos_shell_shade_hide_now();
    mos_home_show(false);
    mos_settings_show(false);
    mos_shell_app_show();
    s_mode = MOS_UI_APP;
    if (!mos_shell_reader_open()) {
        mos_shell_app_hide();
        s_mode = MOS_UI_HOME;
        mos_home_show(true);
        return false;
    }
    mos_display_request_full();
    return true;
}

/* True when `id` is an installed app the launcher can start. Built-in
 * native targets (e.g. "reader") are deliberately not return origins. */
static bool app_installed_by_id(const char* id) {
    if (id == NULL || id[0] == '\0') return false;
    const int n = mos_app_count();
    for (int i = 0; i < n; ++i) {
        mos_app_info_t info;
        if (mos_app_info(i, &info) && strcmp(info.id, id) == 0) return true;
    }
    return false;
}

/* Reopen the originating app after a return-enabled Notes edit (or after the
 * handler launch failed). This is a fresh launch; the source app refreshes
 * its derived index from user/notes itself. A gone source or failed launch
 * lands on Home with an honest message. Explicit Home/other navigation clears
 * the return state earlier, so this only runs for the routed request. */
static void return_to_origin_after_intent(const char* source_id) {
    char source[MOS_INTENT_APP_ID_MAX + 1];
    snprintf(source, sizeof(source), "%.*s", (int)(sizeof(source) - 1),
             source_id != NULL ? source_id : "");
    if (source[0] != '\0' && app_installed_by_id(source)) {
        s_intent_navigating = true;
        const bool launched = open_app_now(source);
        s_intent_navigating = false;
        if (launched) return;
        home_now_explicit();
        return;
    }
    home_now_explicit();
    if (source[0] != '\0') mos_ui_toastf("App not installed: %s", source);
}

/* Runs on the UI task in mos_shell_pump() after submit callbacks returned.
 * The dispatch descriptor holds a ~2 KB owned payload; keep it off the UI
 * task stack (single UI task, no reentrancy). */
static MOS_PSRAM_BSS mos_intent_dispatch_t s_intent_dispatch;

static bool pump_intent_dispatch(void) {
    mos_intent_dispatch_t* dp = &s_intent_dispatch;
    memset(dp, 0, sizeof(*dp));
    dp->struct_size = (uint32_t)sizeof(*dp);
    dp->version = MOS_INTENT_DISPATCH_VERSION;
    const bool ui_busy = mos_shell_overlay_captures_input();
    if (mos_intents_dispatch(dp, (uint32_t)sizeof(*dp), ui_busy) != MOS_OK ||
        dp->request_id == 0) {
        return false;
    }
    const uint32_t action = dp->action;
    if (!dp->dispatch) {
        const char* text = mos_intents_fallback_text(action, dp->outcome);
        if (text && text[0]) mos_ui_toast(text);
        return true;
    }
    if (dp->native_target) {
        if (strcmp(dp->target_id, "reader") == 0 && action == MOS_INTENT_OPEN_BOOK) {
            char absolute[512];
            bool launched = false;
            bool path_ok = false;
            /* A fresh explicit open-book request must not be overridden by a
             * stale card return snapshot. */
            mos_shell_reader_discard_return();
            if (mos_intents_resolve_user_path(dp->intent.path, absolute, sizeof(absolute))) {
                path_ok = true;
                if (mos_shell_reader_is_reading()) {
                    /* Reader is already reading: seek transactionally in place,
                     * keeping the same book/page on any failure. */
                    launched = mos_shell_reader_intent_open_book(
                        absolute, dp->intent.chapter_index, dp->intent.quote);
                } else {
                    bool requested = mos_shell_reader_request_open(
                        absolute, dp->intent.chapter_index, dp->intent.quote);
                    if (requested) {
                        s_intent_navigating = true;
                        launched = open_app_now("reader");
                        s_intent_navigating = false;
                    }
                }
            }
            mos_intents_route_ack(dp->request_id, launched);
            mos_intents_finish_native(dp->request_id, launched ? MOS_INTENT_OUTCOME_OK
                                                                : MOS_INTENT_OUTCOME_FAILED);
            if (!launched) {
                mos_ui_toast(path_ok ? mos_intents_fallback_text(action, MOS_INTENT_OUTCOME_FAILED)
                                     : "Could not resolve the requested book path");
            }
        } else {
            mos_intents_route_ack(dp->request_id, false);
            mos_intents_finish_native(dp->request_id, MOS_INTENT_OUTCOME_UNSUPPORTED);
            mos_ui_toast(mos_intents_fallback_text(action, MOS_INTENT_OUTCOME_UNSUPPORTED));
        }
        return true;
    }

    /* A Flashcards draft or a return-enabled Reader handoff suspends the
     * exact book/page snapshot before the shared app root is cleaned/closed. */
    const bool return_to_origin = !dp->native_target &&
        (dp->intent.flags & MOS_INTENT_FLAG_RETURN_TO_ORIGIN) != 0;
    bool suspended_reader = false;
    if (mos_shell_reader_visible() &&
        (action == MOS_INTENT_CREATE_FLASHCARD || return_to_origin)) {
        suspended_reader = mos_shell_reader_intent_suspend();
    }
    /* Dispatch's own handler launch is part of the routed request, not a user
     * navigation: open_app_now must not abandon the Reader return state. */
    s_intent_navigating = true;
    const bool launched = open_app_now(dp->target_id);
    s_intent_navigating = false;
    mos_intents_route_ack(dp->request_id, launched);
    if (!launched) {
        if (suspended_reader) restore_reader_after_intent();
        mos_ui_toast(mos_intents_fallback_text(action, MOS_INTENT_OUTCOME_FAILED));
        if (return_to_origin) return_to_origin_after_intent(dp->source_id);
        return true;
    }
    s_intent_route_active = true;
    s_intent_request_id = dp->request_id;
    s_intent_restore_reader = suspended_reader;
    s_intent_return_to_origin = return_to_origin;
    if (return_to_origin) {
        snprintf(s_intent_return_source, sizeof(s_intent_return_source), "%.*s",
                 (int)(sizeof(s_intent_return_source) - 1), dp->source_id);
    } else {
        s_intent_return_source[0] = '\0';
    }
    return true;
}

static bool pump_intent_completion(void) {
    if (!s_intent_route_active) return false;
    if (mos_intents_active_request_id() == s_intent_request_id) return false;
    const bool restore = s_intent_restore_reader;
    const bool return_to_origin = s_intent_return_to_origin;
    char source[MOS_INTENT_APP_ID_MAX + 1];
    snprintf(source, sizeof(source), "%.*s", (int)(sizeof(source) - 1),
             s_intent_return_source);
    s_intent_route_active = false;
    s_intent_restore_reader = false;
    s_intent_return_to_origin = false;
    s_intent_return_source[0] = '\0';
    s_intent_request_id = 0;
    if (restore) {
        restore_reader_after_intent();
        return true;
    }
    if (return_to_origin) {
        return_to_origin_after_intent(source);
        return true;
    }
    return false;
}

#ifdef MOS_APP_SWEEP
/* Emulator diagnostic only. Let the UI loop render each app and Home
 * between transitions, including teardown after the last app. */
static void sweep_apps(void) {
    static int index, passed;
    static uint32_t last;
    if (index < 0 || lv_tick_elaps(last) < 1000) return;
    if (s_mode == MOS_UI_APP) {
        home_now();
    } else if (index < mos_app_count()) {
        mos_app_info_t info;
        if (mos_app_info(index, &info) && open_app_now(info.id)) ++passed;
        ++index;
    } else {
        ESP_LOGI(TAG, "app sweep %d/%d stack_free=%u sweep_done", passed, index,
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
        index = -1;
    }
    last = lv_tick_get();
}
#endif

#ifdef MOS_WIFI_AUTOTEST
/* Bring-up diagnostic: open the Wi-Fi page once so the scan runs on a real
 * radio without touch input, then close it. The list and count are logged by
 * shell_wifi.c. */
static void wifi_autotest(void) {
    static int phase; /* 0 wait, 1 open, 2 close, 3 done */
    static uint32_t last;
    if (phase == 3) return;
    if (last == 0) last = lv_tick_get();
    if (phase == 0 && lv_tick_elaps(last) >= 8000) {
        phase = 1;
        last = lv_tick_get();
        mos_wifi_open();
        ESP_LOGI(TAG, "wifi autotest: page open, visible=%d", mos_wifi_visible());
    } else if (phase == 1 && lv_tick_elaps(last) >= 12000) {
        phase = 3;
        mos_wifi_close();
        ESP_LOGI(TAG, "wifi autotest: page closed, visible=%d", mos_wifi_visible());
    }
}
#endif

bool mos_shell_pump(void) {
    if (!s_queue) return false;
    bool did = false;
#ifdef MOS_CAMERA_AUTOTEST
    extern void mos_camera_autotest(void);
    mos_camera_autotest();
#endif
#ifdef MOS_READER_AUTOTEST
    extern void mos_shell_reader_autotest(void);
    mos_shell_reader_autotest();
#endif
#ifdef MOS_READER_FLASHCARDS_AUTOTEST
    extern void mos_shell_reader_flashcards_autotest(void);
    mos_shell_reader_flashcards_autotest();
#endif
#ifdef MOS_APP_SWEEP
    sweep_apps();
#endif
#ifdef MOS_WIFI_AUTOTEST
    wifi_autotest();
#endif
    /* Unload only after the app's callback has returned to the UI loop. */
    if (s_mode == MOS_UI_APP && mos_runtime_exit_requested() && !mos_shell_overlay_captures_input()) {
        home_now();
        did = true;
    }
    /* Drain cancelled fetches even when another app owns the root. */
    mos_shell_web_poll();
    req_t r;
    while (xQueueReceive(s_queue, &r, 0) == pdTRUE) {
        did = true;
        switch (r.kind) {
            case REQ_TOAST:
                mos_ui_toast(r.text);
                break;
            case REQ_STATUS:
                mos_ui_set_status(r.text);
                break;
            case REQ_HOME:
                home_now_explicit();
                break;
            case REQ_HOME_RETURN:
                home_now();
                break;
            case REQ_SETTINGS:
                show_settings_now();
                break;
            case REQ_OPEN:
                open_app_now(r.text);
                break;
            case REQ_OVERLAY_SHOW:
                mos_shell_overlay_show_now(r.overlay, r.text, r.number);
                break;
            case REQ_OVERLAY_HIDE:
                mos_shell_overlay_hide_now();
                break;
            case REQ_SYSEVENT:
                mos_shell_overlay_on_event(r.event, r.text);
                break;
            case REQ_SHADE_SHOW:
                mos_shell_shade_show_now(r.shade);
                break;
            case REQ_SHADE_HIDE:
                mos_shell_shade_hide_now();
                break;
            case REQ_NOTIFY:
                mos_shade_notify_now(r.note_title, r.note_body, r.app_id);
                break;
            default:
                break;
        }
    }
    if (pump_intent_dispatch()) did = true;
    if (pump_intent_completion()) did = true;
    return did;
}

/* ----------------------------------------------------------------- public -- */

bool mos_shell_open_app(const char* app_id) {
    if (!s_started || !app_id || !app_id[0]) return false;
    if (!mos_display_on_ui_task()) {
        enqueue(REQ_OPEN, app_id);
        return true; /* queued; the UI task reports failures as a toast */
    }
    mos_display_lock();
    const bool ok = open_app_now(app_id);
    mos_display_unlock();
    return ok;
}

void mos_shell_toast(const char* text) {
    if (!s_started || !text || !text[0]) return;
    if (mos_display_on_ui_task() && s_queue && uxQueueMessagesWaiting(s_queue) == 0) {
        mos_display_lock();
        mos_ui_toast(text);
        mos_display_unlock();
        return;
    }
    enqueue(REQ_TOAST, text);
}

void mos_shell_status(const char* text) {
    if (!s_started) return;
    if (mos_display_on_ui_task() && s_queue && uxQueueMessagesWaiting(s_queue) == 0) {
        mos_display_lock();
        mos_ui_set_status(text);
        mos_display_unlock();
        return;
    }
    enqueue(REQ_STATUS, text ? text : "");
}

/* ------------------------------------------------------- system overlays -- */

void mos_shell_overlay_show(mos_shell_overlay_t kind, const char* caller_name,
                            const char* caller_number) {
    if (kind == MOS_SHELL_OVERLAY_NONE) {
        mos_shell_overlay_hide();
        return;
    }
    if (!s_started) {
        ESP_LOGW(TAG, "overlay %d before shell start; dropped", (int)kind);
        return;
    }
    if (!mos_display_on_ui_task()) {
        enqueue_overlay(kind, caller_name, caller_number);
        return;
    }
    mos_display_lock();
    mos_shell_overlay_show_now(kind, caller_name ? caller_name : "",
                               caller_number ? caller_number : "");
    mos_display_unlock();
}

void mos_shell_overlay_hide(void) {
    if (!s_started) return;
    if (!mos_display_on_ui_task()) {
        enqueue(REQ_OVERLAY_HIDE, NULL);
        return;
    }
    mos_display_lock();
    mos_shell_overlay_hide_now();
    mos_display_unlock();
}

/* ----------------------------------------------------------------- shades -- */

void mos_shell_shade_show(mos_shell_shade_t kind) {
    if (kind == MOS_SHELL_SHADE_NONE) {
        mos_shell_shade_hide();
        return;
    }
    if (!s_started) {
        ESP_LOGW(TAG, "shade %d before shell start; dropped", (int)kind);
        return;
    }
    if (!mos_display_on_ui_task()) {
        enqueue_shade(kind);
        return;
    }
    mos_display_lock();
    mos_shell_shade_show_now(kind);
    mos_display_unlock();
}

void mos_shell_shade_hide(void) {
    if (!s_started) return;
    if (!mos_display_on_ui_task()) {
        enqueue_shade(MOS_SHELL_SHADE_NONE);
        return;
    }
    mos_display_lock();
    mos_shell_shade_hide_now();
    mos_display_unlock();
}

void mos_shell_notify(const char* title, const char* body, const char* app_id) {
    if (!s_started || !title || !title[0]) return;
    if (mos_display_on_ui_task() && s_queue && uxQueueMessagesWaiting(s_queue) == 0) {
        mos_display_lock();
        mos_shade_notify_now(title, body, app_id);
        mos_display_unlock();
        return;
    }
    enqueue_notify(title, body, app_id);
}

void mos_shell_system_event(mos_shell_event_t kind, const char* payload) {
    if (!s_started) {
        ESP_LOGW(TAG, "system event %d before shell start; dropped", (int)kind);
        return;
    }
    if (!mos_display_on_ui_task()) {
        enqueue_event(kind, payload);
        return;
    }
    mos_display_lock();
    mos_shell_overlay_on_event(kind, payload ? payload : "");
    mos_display_unlock();
}

void mos_shell_start(void) {
    if (s_started) return;
    s_started = true;

    s_queue = xQueueCreate(8, sizeof(req_t));
    if (!s_queue) ESP_LOGW(TAG, "no shell queue; cross-task calls will be dropped");

    if (mos_display_init() != 0) {
        ESP_LOGE(TAG, "display init failed; shell disabled");
        return;
    }

    lv_obj_t* scr = mos_ui_screen();
    lv_obj_remove_style_all(scr);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);

    mos_shell_abi_init();
    if (mos_runtime_set_ui_group != NULL) {
        mos_runtime_set_ui_group(mos_shell_abi_group());
        ESP_LOGI(TAG, "abi ui group registered with the runtime");
    } else {
        ESP_LOGW(TAG, "mos_runtime_set_ui_group() not provided yet; ui group not registered");
    }

    mos_ui_build_chrome(scr);
    mos_home_build(scr);
    mos_settings_build(scr);
    mos_shell_app_root();
    mos_shell_overlay_init();
    mos_shell_shade_init();
    mos_update_ui_init();

    /* Before mos_display_start(): after that only the mos_ui task may touch
     * LVGL, and a toast made here raced its timer (panic on 2026-12-20). */
    const char* crash = mos_runtime_last_crash();
    if (crash && crash[0]) mos_ui_toastf("Last app crashed: %s", crash);
    mos_swupdate_boot_report(); /* "mOS updated to ..." after an install */

    s_mode = MOS_UI_HOME;
    mos_display_request_full();
    mos_display_start();

    ESP_LOGI(TAG, "shell ready (%dx%d)", (int)lv_display_get_horizontal_resolution(mos_display_get()),
             (int)lv_display_get_vertical_resolution(mos_display_get()));
    mos_firmware_boot_ready();
}
