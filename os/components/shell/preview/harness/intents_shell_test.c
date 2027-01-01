/*
 * Shell intent/return selftest for the notebook handoff contract.
 *
 * Links the real mos_shell.c and mos_intents.c against tiny host stubs so the
 * actual shell pump, dispatch, route acknowledgement and return-to-origin code
 * runs. Scenario input is the public ABI seam (mos_intents_submit_app) and the
 * real runtime take/finish calls, while mos_shell_reader_* and the app launcher
 * are observations recorded by the stubs.
 *
 * Exit code 0 on success, 10 on any failed check.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lvgl.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "mos_api.h"
#include "mos_firmware.h"
#include "mos_intents.h"
#include "mos_manifest.h"
#include "mos_rt.h"
#include "mos_runtime.h"
#include "shell_internal.h"

/* --------------------------------------------------------------- checks -- */

static int s_failures;

#define CHECK(cond, what)                                                        \
    do {                                                                         \
        if (!(cond)) {                                                           \
            ++s_failures;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (what));      \
        }                                                                        \
    } while (0)

/* ----------------------------------------------------------- fake runtime -- */

#define MAX_FAKE_APPS 8

typedef struct {
    bool present;
    mos_app_record_t record;
} fake_app_t;

static fake_app_t s_apps[MAX_FAKE_APPS];
static int s_app_count;

static void fake_apps_clear(void) {
    memset(s_apps, 0, sizeof(s_apps));
    s_app_count = 0;
}

static void fake_app_set(const char* id, const char* name, uint32_t permissions,
                         uint32_t intents) {
    for (int i = 0; i < s_app_count; ++i) {
        if (strcmp(s_apps[i].record.info.id, id) == 0) {
            s_apps[i].present = true;
            s_apps[i].record.permissions = permissions;
            s_apps[i].record.intents = intents;
            snprintf(s_apps[i].record.info.name, sizeof(s_apps[i].record.info.name), "%s", name);
            return;
        }
    }
    if (s_app_count >= MAX_FAKE_APPS) return;
    fake_app_t* app = &s_apps[s_app_count++];
    memset(app, 0, sizeof(*app));
    app->present = true;
    snprintf(app->record.info.id, sizeof(app->record.info.id), "%s", id);
    snprintf(app->record.info.name, sizeof(app->record.info.name), "%s", name);
    snprintf(app->record.info.version, sizeof(app->record.info.version), "1.0.0");
    app->record.permissions = permissions;
    app->record.intents = intents;
}

static void fake_app_remove(const char* id) {
    for (int i = 0; i < s_app_count; ++i) {
        if (strcmp(s_apps[i].record.info.id, id) == 0) s_apps[i].present = false;
    }
}

int mos_app_count(void) { return s_app_count; }

bool mos_app_info(int32_t index, mos_app_info_t* out) {
    if (index < 0 || index >= s_app_count || out == NULL) return false;
    if (!s_apps[index].present) return false;
    *out = s_apps[index].record.info;
    return true;
}

const mos_app_record_t* mos_registry_find(const char* id) {
    if (id == NULL) return NULL;
    for (int i = 0; i < s_app_count; ++i) {
        if (s_apps[i].present && strcmp(s_apps[i].record.info.id, id) == 0) {
            return &s_apps[i].record;
        }
    }
    return NULL;
}

static char s_launch_log[8][48];
static int s_launch_count;
static char s_launch_fail_id[48];
static int s_launch_fail_rc;
static int s_app_close_calls;
static bool s_exit_requested;

int mos_app_launch(const char* id) {
    if (s_launch_count < 8) {
        snprintf(s_launch_log[s_launch_count++], sizeof(s_launch_log[0]), "%s",
                 id != NULL ? id : "");
    }
    if (id != NULL && s_launch_fail_id[0] != '\0' &&
        strcmp(id, s_launch_fail_id) == 0) {
        return s_launch_fail_rc != 0 ? s_launch_fail_rc : -1;
    }
    return 0;
}

void mos_app_close(void) { ++s_app_close_calls; }
bool mos_runtime_exit_requested(void) { return s_exit_requested; }
const char* mos_runtime_last_crash(void) { return NULL; }
const struct mos_api* mos_runtime_api(void) { return NULL; }
void mos_runtime_set_ui_group(const struct mos_api* api) { (void)api; }

/* -------------------------------------------------- runtime helper stubs -- */

bool mos_app_id_valid(const char* id) {
    if (id == NULL || id[0] == '\0' || strlen(id) > MOS_INTENT_APP_ID_MAX) return false;
    for (const char* p = id; *p != '\0'; ++p) {
        const char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.')) {
            return false;
        }
    }
    return true;
}

bool mos_path_user_resolve(char* out, size_t cap, const char* path, bool allow_root) {
    if (path == NULL || strncmp(path, "user/", 5) != 0) return false;
    if (strstr(path, "..") != NULL || strstr(path, "//") != NULL ||
        strchr(path, '\\') != NULL || strchr(path, ':') != NULL) {
        return false;
    }
    if (strlen(path) <= 5 && !allow_root) return false;
    if (out != NULL && cap > 0) snprintf(out, cap, "/user/%s", path + 5);
    return true;
}

bool mos_user_access(uint32_t permissions, bool write) {
    if (write) return (permissions & MOS_PERM_USER_WRITE) != 0;
    return (permissions & (MOS_PERM_USER_READ | MOS_PERM_USER_WRITE)) != 0;
}

void mos_rt_log(int level, const char* fmt, ...) {
    (void)level;
    (void)fmt;
}

/* ---------------------------------------------------------- shell stubs -- */

static char s_toast[192];
static int s_toast_count;
static int s_home_show_calls;
static bool s_overlay_captures;
static bool s_firmware_busy;
static bool s_shade_visible;
static bool s_dialog_active;

static bool s_reader_visible;
static bool s_reader_suspend;
static bool s_reader_suspend_calls;
static int s_reader_open_calls;
static int s_reader_suspend_count;
static int s_reader_request_count;
static int s_reader_discard_count;
static bool s_reader_open_ok = true;

bool mos_firmware_busy(void) { return s_firmware_busy; }
void mos_firmware_boot_ready(void) {}

bool mos_shell_overlay_captures_input(void) { return s_overlay_captures; }
bool mos_shell_overlay_handle_key(mos_hal_key_id_t id) {
    (void)id;
    return false;
}
void mos_shell_overlay_init(void) {}
void mos_shell_overlay_show_now(mos_shell_overlay_t kind, const char* name,
                                const char* number) {
    (void)kind;
    (void)name;
    (void)number;
}
void mos_shell_overlay_hide_now(void) {}
void mos_shell_overlay_on_event(mos_shell_event_t kind, const char* payload) {
    (void)kind;
    (void)payload;
}

bool mos_shell_shade_visible(void) { return s_shade_visible; }
void mos_shell_shade_init(void) {}
void mos_shell_shade_show_now(mos_shell_shade_t kind) { (void)kind; }
void mos_shell_shade_hide_now(void) { s_shade_visible = false; }
void mos_shade_notify_now(const char* title, const char* body, const char* app_id) {
    (void)title;
    (void)body;
    (void)app_id;
}

void mos_shell_abi_init(void) {}
const struct mos_api* mos_shell_abi_group(void) { return NULL; }

bool mos_addapp_close(void) { return false; }
bool mos_wifi_close(void) { return false; }
bool mos_bluetooth_close(void) { return false; }
bool mos_transfer_close(void) { return false; }

bool mos_camera_open(const char* id) {
    (void)id;
    return false;
}
void mos_camera_close(void) {}
static bool s_web_open;
bool mos_shell_web_open(void) { s_web_open = true; return true; }
void mos_shell_web_poll(void) {}
void mos_shell_web_close(void) { s_web_open = false; }

void mos_ui_set_status(const char* text) { (void)text; }
static void record_toast(const char* text) {
    ++s_toast_count;
    snprintf(s_toast, sizeof(s_toast), "%s", text != NULL ? text : "");
}
void mos_ui_toast(const char* text) { record_toast(text); }
void mos_ui_toast_hold(const char* text) { record_toast(text); }
void mos_ui_toast_release(void) {}
void mos_ui_toastf(const char* fmt, ...) {
    char text[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    record_toast(text);
}
bool mos_ui_dialog_active(void) { return s_dialog_active; }
void mos_ui_dialog_dismiss(void) { s_dialog_active = false; }
void mos_ui_dialog_answer(int answer) { (void)answer; }

lv_obj_t* mos_ui_screen(void) { return NULL; }
void mos_ui_build_chrome(lv_obj_t* screen) { (void)screen; }
lv_obj_t* mos_obj(lv_obj_t* parent) {
    (void)parent;
    return NULL;
}

void mos_home_build(lv_obj_t* screen) { (void)screen; }
void mos_home_show(bool show) {
    if (show) ++s_home_show_calls;
}
void mos_settings_build(lv_obj_t* screen) { (void)screen; }
void mos_settings_show(bool show) { (void)show; }
bool mos_settings_back(void) { return false; }

int mos_display_init(void) { return 0; }
void mos_display_start(void) {}
void mos_display_request_full(void) {}
void mos_display_request_transition(void) {}
void mos_update_ui_init(void) {}
void mos_swupdate_boot_report(void) {}
bool mos_swupdate_visible(void) { return false; }
bool mos_swupdate_close(void) { return false; }
void mos_display_lock(void) {}
void mos_display_unlock(void) {}
bool mos_display_on_ui_task(void) { return true; }
lv_display_t* mos_display_get(void) { return NULL; }
lv_group_t* mos_input_app_group(void) { return NULL; }

/* Reader seams declared in mos_shell.c (shell_reader.c on device). */
bool mos_shell_reader_open(void) {
    ++s_reader_open_calls;
    return s_reader_open_ok;
}
bool mos_shell_reader_back(void) { return false; }
bool mos_shell_reader_visible(void) { return s_reader_visible; }
void mos_shell_reader_close(void) {}
bool mos_shell_reader_intent_suspend(void) {
    ++s_reader_suspend_count;
    return s_reader_suspend;
}
bool mos_shell_reader_request_open(const char* path, int chapter_index, const char* quote) {
    (void)path;
    (void)chapter_index;
    (void)quote;
    ++s_reader_request_count;
    return true;
}
bool mos_shell_reader_intent_open_book(const char* path, int chapter_index,
                                       const char* quote) {
    (void)path;
    (void)chapter_index;
    (void)quote;
    return true;
}
bool mos_shell_reader_is_reading(void) { return false; }
void mos_shell_reader_discard_return(void) { ++s_reader_discard_count; }

/* ----------------------------------------------------------- LVGL stubs -- */

lv_color_t lv_color_white(void) {
    lv_color_t color;
    memset(&color, 0, sizeof(color));
    return color;
}
int32_t lv_display_get_horizontal_resolution(const lv_display_t* disp) {
    (void)disp;
    return 684;
}
int32_t lv_display_get_vertical_resolution(const lv_display_t* disp) {
    (void)disp;
    return 1216;
}
void lv_obj_add_flag(lv_obj_t* obj, lv_obj_flag_t flag) {
    (void)obj;
    (void)flag;
}
void lv_obj_remove_flag(lv_obj_t* obj, lv_obj_flag_t flag) {
    (void)obj;
    (void)flag;
}
void lv_obj_clean(lv_obj_t* obj) { (void)obj; }
void lv_obj_remove_style_all(lv_obj_t* obj) { (void)obj; }
void lv_obj_set_pos(lv_obj_t* obj, int32_t x, int32_t y) {
    (void)obj;
    (void)x;
    (void)y;
}
void lv_obj_set_size(lv_obj_t* obj, int32_t w, int32_t h) {
    (void)obj;
    (void)w;
    (void)h;
}
void lv_obj_set_style_bg_color(lv_obj_t* obj, lv_color_t value, lv_style_selector_t selector) {
    (void)obj;
    (void)value;
    (void)selector;
}
void lv_obj_set_style_bg_opa(lv_obj_t* obj, lv_opa_t value, lv_style_selector_t selector) {
    (void)obj;
    (void)value;
    (void)selector;
}
void lv_obj_set_style_pad_top(lv_obj_t* obj, int32_t value, lv_style_selector_t selector) {
    (void)obj;
    (void)value;
    (void)selector;
}
void lv_obj_set_style_pad_bottom(lv_obj_t* obj, int32_t value, lv_style_selector_t selector) {
    (void)obj;
    (void)value;
    (void)selector;
}
void lv_obj_set_style_pad_left(lv_obj_t* obj, int32_t value, lv_style_selector_t selector) {
    (void)obj;
    (void)value;
    (void)selector;
}
void lv_obj_set_style_pad_right(lv_obj_t* obj, int32_t value, lv_style_selector_t selector) {
    (void)obj;
    (void)value;
    (void)selector;
}
void lv_group_remove_all_objs(lv_group_t* group) { (void)group; }

/* --------------------------------------------------- FreeRTOS host stubs -- */

typedef struct {
    uint8_t* buffer;
    UBaseType_t capacity;
    UBaseType_t item_size;
    UBaseType_t head;
    UBaseType_t count;
} fake_queue_t;

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size) {
    if (length == 0 || item_size == 0) return NULL;
    fake_queue_t* queue = (fake_queue_t*)calloc(1, sizeof(*queue));
    if (queue == NULL) return NULL;
    queue->buffer = (uint8_t*)calloc(length, item_size);
    if (queue->buffer == NULL) {
        free(queue);
        return NULL;
    }
    queue->capacity = length;
    queue->item_size = item_size;
    return (QueueHandle_t)queue;
}
BaseType_t xQueueSend(QueueHandle_t handle, const void* item, TickType_t ticks) {
    (void)ticks;
    fake_queue_t* queue = (fake_queue_t*)handle;
    if (queue == NULL || item == NULL || queue->count >= queue->capacity) return pdFALSE;
    const UBaseType_t slot = (queue->head + queue->count) % queue->capacity;
    memcpy(queue->buffer + (size_t)slot * queue->item_size, item, queue->item_size);
    ++queue->count;
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t handle, void* item, TickType_t ticks) {
    (void)ticks;
    fake_queue_t* queue = (fake_queue_t*)handle;
    if (queue == NULL || item == NULL || queue->count == 0) return pdFALSE;
    memcpy(item, queue->buffer + (size_t)queue->head * queue->item_size, queue->item_size);
    queue->head = (queue->head + 1) % queue->capacity;
    --queue->count;
    return pdTRUE;
}
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t handle) {
    fake_queue_t* queue = (fake_queue_t*)handle;
    return queue != NULL ? queue->count : 0;
}
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task) {
    (void)task;
    return 0;
}
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (SemaphoreHandle_t)(uintptr_t)1; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t ticks) {
    (void)semaphore;
    (void)ticks;
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore) {
    (void)semaphore;
    return pdTRUE;
}

/* ----------------------------------------------------------- test helpers -- */

static const uint32_t kSourcePerms = MOS_PERM_USER_READ | MOS_PERM_USER_WRITE;
static const uint32_t kNotesPerms = MOS_PERM_USER_READ | MOS_PERM_USER_WRITE;
static const uint32_t kFlashPerms = MOS_PERM_USER_READ;

static void apps_default(bool vault_present) {
    fake_apps_clear();
    fake_app_set("notes", "Notes", kNotesPerms,
                 mos_intents_action_bit(MOS_INTENT_OPEN_DAILY_NOTE) |
                     mos_intents_action_bit(MOS_INTENT_OPEN_PATH) |
                     mos_intents_action_bit(MOS_INTENT_EDIT_NOTE) |
                     mos_intents_action_bit(MOS_INTENT_EDIT_DAILY_NOTE));
    fake_app_set("flashcards", "Flashcards", kFlashPerms,
                 mos_intents_action_bit(MOS_INTENT_CREATE_FLASHCARD));
    if (vault_present) fake_app_set("vault", "Vault", kSourcePerms, 0);
}

static void reset_run(bool vault_present) {
    mos_intents_reset();
    apps_default(vault_present);
    s_launch_count = 0;
    memset(s_launch_log, 0, sizeof(s_launch_log));
    s_launch_fail_id[0] = '\0';
    s_launch_fail_rc = 0;
    s_app_close_calls = 0;
    s_exit_requested = false;
    s_toast[0] = '\0';
    s_toast_count = 0;
    s_home_show_calls = 0;
    s_overlay_captures = false;
    s_firmware_busy = false;
    s_shade_visible = false;
    s_dialog_active = false;
    s_reader_visible = false;
    s_reader_suspend = false;
    s_reader_suspend_count = 0;
    s_reader_open_calls = 0;
    s_reader_request_count = 0;
    s_reader_discard_count = 0;
    s_reader_open_ok = true;
    mos_shell_home();
}

static bool launch_log_is(const char* a, const char* b) {
    return (a == NULL || (s_launch_count >= 1 && strcmp(s_launch_log[0], a) == 0)) &&
           (b == NULL || (s_launch_count >= 2 && strcmp(s_launch_log[1], b) == 0)) &&
           s_launch_count == (a == NULL ? 0 : (b == NULL ? 1 : 2));
}

static void intent_init(mos_intent_t* intent, uint32_t action, uint32_t flags) {
    memset(intent, 0, sizeof(*intent));
    intent->struct_size = (uint32_t)sizeof(*intent);
    intent->version = MOS_INTENT_VERSION;
    intent->action = action;
    intent->flags = flags;
    intent->chapter_index = -1;
    intent->page = -1;
}

static void take_result_init(mos_intent_t* out) {
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_INTENT_VERSION;
}

static bool submit_edit(uint32_t action, uint32_t flags, const char* path,
                        const char* date, uint32_t* req_out) {
    mos_intent_t intent;
    intent_init(&intent, action, flags);
    if (path != NULL) snprintf(intent.path, sizeof(intent.path), "%s", path);
    if (date != NULL) snprintf(intent.date, sizeof(intent.date), "%s", date);
    uint32_t req = 0;
    if (mos_intents_submit_app("vault", kSourcePerms, &intent,
                               (uint32_t)sizeof(intent), &req) != MOS_OK) {
        return false;
    }
    if (req_out != NULL) *req_out = req;
    return true;
}

static bool submit_native(uint32_t action, uint32_t flags, const char* path,
                          const char* word, const char* definition, uint32_t* req_out) {
    mos_intent_t intent;
    intent_init(&intent, action, flags);
    if (path != NULL) snprintf(intent.path, sizeof(intent.path), "%s", path);
    if (word != NULL) snprintf(intent.word, sizeof(intent.word), "%s", word);
    if (definition != NULL) {
        snprintf(intent.definition, sizeof(intent.definition), "%s", definition);
    }
    if (action == MOS_INTENT_OPEN_BOOK) {
        intent.chapter_index = 3;
        snprintf(intent.quote, sizeof(intent.quote), "%s", "Selected passage");
    }
    uint32_t req = 0;
    if (mos_intents_submit_native("reader", &intent, (uint32_t)sizeof(intent), &req) !=
        MOS_OK) {
        return false;
    }
    if (req_out != NULL) *req_out = req;
    return true;
}

static bool handler_take(const char* app, uint32_t perms, uint32_t req) {
    mos_intent_t taken;
    take_result_init(&taken);
    return mos_intents_take_app(app, perms, req, &taken, (uint32_t)sizeof(taken)) ==
           MOS_OK;
}

/* ---------------------------------------------------------------- tests -- */

static void test_return_on_save_cancel_fail(void) {
    const uint32_t outcomes[] = {MOS_INTENT_OUTCOME_OK, MOS_INTENT_OUTCOME_CANCELLED,
                                 MOS_INTENT_OUTCOME_FAILED};
    for (size_t i = 0; i < sizeof(outcomes) / sizeof(outcomes[0]); ++i) {
        reset_run(true);
        uint32_t req = 0;
        CHECK(submit_edit(MOS_INTENT_EDIT_NOTE,
                          MOS_INTENT_FLAG_CREATE_NEW | MOS_INTENT_FLAG_RETURN_TO_ORIGIN,
                          "user/notes/work/plan.md", NULL, &req),
              "submit edit-note failed");
        mos_shell_pump();
        CHECK(launch_log_is("notes", NULL), "edit-note did not launch Notes");
        CHECK(mos_shell_mode() == MOS_UI_APP, "Notes not foreground");
        CHECK(handler_take("notes", kNotesPerms, req), "Notes could not take edit");
        CHECK(mos_intents_active_request_id() == req,
              "deferred finish: request not pending while editing");
        for (int pump = 0; pump < 4; ++pump) mos_shell_pump();
        CHECK(launch_log_is("notes", NULL),
              "shell returned to the source before the session ended");
        CHECK(mos_intents_finish_app("notes", kNotesPerms, req, outcomes[i]) == MOS_OK,
              "Notes finish failed");
        mos_shell_pump();
        CHECK(launch_log_is("notes", "vault"),
              "terminal edit did not reopen the originating Vault");
        CHECK(mos_shell_mode() == MOS_UI_APP, "returned Vault not foreground");
    }
}

static void test_return_on_handler_close(void) {
    reset_run(true);
    uint32_t req = 0;
    CHECK(submit_edit(MOS_INTENT_EDIT_DAILY_NOTE, MOS_INTENT_FLAG_RETURN_TO_ORIGIN,
                      NULL, "2026-12-17", &req),
          "submit edit-daily-note failed");
    mos_shell_pump();
    CHECK(launch_log_is("notes", NULL), "daily edit did not launch Notes");
    CHECK(handler_take("notes", kNotesPerms, req), "Notes could not take daily edit");
    /* Handler app closes without finish: runtime cancels it; running app exit
     * is requested as on a real Back/close, then the shell must return. */
    s_exit_requested = true;
    mos_intents_on_app_released("notes");
    mos_shell_pump();
    CHECK(launch_log_is("notes", "vault"),
          "handler close did not reopen the originating Vault");
    CHECK(mos_shell_mode() == MOS_UI_APP, "Vault not foreground after handler close");
}

static void test_return_on_launch_failure(void) {
    reset_run(true);
    snprintf(s_launch_fail_id, sizeof(s_launch_fail_id), "notes");
    s_launch_fail_rc = -1;
    uint32_t req = 0;
    CHECK(submit_edit(MOS_INTENT_EDIT_NOTE, MOS_INTENT_FLAG_RETURN_TO_ORIGIN,
                      "user/notes/a.md", NULL, &req),
          "launch-failure submit failed");
    mos_shell_pump();
    CHECK(launch_log_is("notes", "vault"),
          "handler launch failure did not reopen the originating Vault");
    CHECK(mos_shell_mode() == MOS_UI_APP, "Vault not foreground after launch failure");
    CHECK(mos_intents_active_request_id() == 0, "failed launch left intent active");
}

static void test_missing_source_fallbacks(void) {
    /* Source disappears during the edit session. */
    reset_run(true);
    uint32_t req = 0;
    CHECK(submit_edit(MOS_INTENT_EDIT_NOTE, MOS_INTENT_FLAG_RETURN_TO_ORIGIN,
                      "user/notes/a.md", NULL, &req),
          "missing-source submit failed");
    mos_shell_pump();
    CHECK(handler_take("notes", kNotesPerms, req), "missing-source take failed");
    fake_app_remove("vault");
    CHECK(mos_intents_finish_app("notes", kNotesPerms, req, MOS_INTENT_OUTCOME_OK) == MOS_OK,
          "missing-source finish failed");
    mos_shell_pump();
    CHECK(launch_log_is("notes", NULL),
          "missing source should not launch anything");
    CHECK(mos_shell_mode() == MOS_UI_HOME, "missing source did not fall back Home");
    CHECK(strstr(s_toast, "not installed") != NULL,
          "missing source fallback was not explained");
    CHECK(s_app_close_calls > 0, "handler app was not closed for the Home fallback");

    /* Source is already gone when the handler launch fails. */
    reset_run(false);
    snprintf(s_launch_fail_id, sizeof(s_launch_fail_id), "notes");
    s_launch_fail_rc = -1;
    CHECK(submit_edit(MOS_INTENT_EDIT_NOTE, MOS_INTENT_FLAG_RETURN_TO_ORIGIN,
                      "user/notes/a.md", NULL, &req),
          "missing-source launch-failure submit failed");
    mos_shell_pump();
    CHECK(launch_log_is("notes", NULL),
          "missing source was launched after handler failure");
    CHECK(mos_shell_mode() == MOS_UI_HOME,
          "missing source launch failure did not fall back Home");
}

static void test_non_return_and_old_handler(void) {
    /* A non-return edit keeps the existing finish/immediate-open contract:
     * the shell does not relaunch the source. */
    reset_run(true);
    uint32_t req = 0;
    CHECK(submit_edit(MOS_INTENT_EDIT_NOTE, 0, "user/notes/a.md", NULL, &req),
          "non-return submit failed");
    mos_shell_pump();
    CHECK(launch_log_is("notes", NULL), "non-return intent did not launch Notes");
    CHECK(handler_take("notes", kNotesPerms, req), "non-return take failed");
    CHECK(mos_intents_finish_app("notes", kNotesPerms, req, MOS_INTENT_OUTCOME_OK) == MOS_OK,
          "non-return finish failed");
    mos_shell_pump();
    CHECK(launch_log_is("notes", NULL),
          "non-return intent unexpectedly reopened the source");
    CHECK(mos_shell_mode() == MOS_UI_APP, "non-return intent changed the foreground app");

    /* Old Notes package (no edit-note declaration) is not handed the handoff;
     * the source stays in front with the honest unavailable fallback. */
    reset_run(true);
    fake_app_set("notes", "Notes", kNotesPerms,
                 mos_intents_action_bit(MOS_INTENT_OPEN_DAILY_NOTE) |
                     mos_intents_action_bit(MOS_INTENT_OPEN_PATH));
    CHECK(submit_edit(MOS_INTENT_EDIT_NOTE, MOS_INTENT_FLAG_RETURN_TO_ORIGIN,
                      "user/notes/a.md", NULL, &req),
          "old-handler submit failed");
    mos_shell_pump();
    CHECK(launch_log_is(NULL, NULL), "old Notes was launched for edit-note");
    CHECK(mos_intents_active_request_id() == 0, "old-handler request stayed active");
    CHECK(strstr(s_toast, "Notes is not installed") != NULL,
          "old-handler fallback text missing");
}

static void test_native_reader_behaviour_unchanged(void) {
    /* Navigation-style open-book still targets the native Reader and is not
     * treated as a return-enabled app handoff. */
    reset_run(true);
    uint32_t req = 0;
    CHECK(submit_native(MOS_INTENT_OPEN_BOOK, 0, "user/books/Dune.epub", NULL, NULL, &req),
          "native open-book submit failed");
    mos_shell_pump();
    CHECK(s_reader_open_calls == 1, "open-book did not open the native Reader");
    CHECK(launch_log_is(NULL, NULL), "open-book launched an app");
    CHECK(mos_intents_active_request_id() == 0, "open-book request stayed active");
    CHECK(mos_shell_mode() == MOS_UI_APP, "native Reader not foreground");

    /* A native Reader flashcard draft still suspends/restores the Reader and
     * does not become an app return. */
    reset_run(true);
    s_reader_visible = true;
    s_reader_suspend = true;
    CHECK(submit_native(MOS_INTENT_CREATE_FLASHCARD, 0, NULL, "Ephemeral",
                        "Lasting for a very short time.", &req),
          "native flashcard submit failed");
    mos_shell_pump();
    CHECK(s_reader_suspend_count == 1, "Reader snapshot was not suspended");
    CHECK(launch_log_is("flashcards", NULL), "flashcard draft did not launch Notes?");
    CHECK(handler_take("flashcards", kFlashPerms, req), "flashcards could not take draft");
    CHECK(mos_intents_finish_app("flashcards", kFlashPerms, req,
                                 MOS_INTENT_OUTCOME_CANCELLED) == MOS_OK,
          "flashcard finish failed");
    const int opens_before = s_reader_open_calls;
    mos_shell_pump();
    CHECK(s_reader_open_calls == opens_before + 1,
          "flashcard cancel did not restore the native Reader");
    CHECK(launch_log_is("flashcards", NULL),
          "flashcard cancel relaunched an app source");
    CHECK(mos_shell_mode() == MOS_UI_APP, "restored Reader not foreground");
}

int main(void) {
    mos_shell_start();
    mos_intents_init();
    mos_intents_reset();
    mos_shell_home();
    s_web_open = true;
    mos_shell_app_hide();
    CHECK(!s_web_open, "app teardown left Web attached to the shared root");
    test_return_on_save_cancel_fail();
    test_return_on_handler_close();
    test_return_on_launch_failure();
    test_missing_source_fallbacks();
    test_non_return_and_old_handler();
    test_native_reader_behaviour_unchanged();
    printf("intent handoff selftest: %s\n", s_failures == 0 ? "ok" : "FAILED");
    return s_failures == 0 ? 0 : 10;
}
