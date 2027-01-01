/*
 * mock_host.h â€” scripted host harness for the W8 utility apps.
 *
 * One shared copy (kept in sdk/host) so app tests use the same behaviour:
 * widget recording, a tiny in-memory file system, settable time and
 * notification counters. Compile a test with:
 *
 *   gcc -I sdk/include apps/<app>/tests/test_<app>.c -o /tmp/test_<app>
 *
 * The test includes the app source textually, so it can read the app's static
 * state (label handles, history) directly.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mos_api.h"

/* P1-09 portable SDK-only civil/snapshot math helper. */
#include "mos_time_math.h"

/* The harness is a header: every test uses a different subset of it. */
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"

#define MOCK_MAX_WIDGETS 160
#define MOCK_MAX_ROWS 64
#define MOCK_FS_MAX 40
#define MOCK_FS_DATA 2048
#define MOCK_FS_HANDLES 8

typedef struct {
    char kind[16];
    char text[256];
    mos_rect_t rect;
    mos_event_cb cb;
    void* context;
    int32_t font_size;
    bool filled;
    bool visible;
    bool enabled;
    int32_t id;
} MockWidget;

typedef struct {
    char path[96];
    bool dir;
    int64_t size;
    char data[MOCK_FS_DATA];
} MockFsNode;

static struct mos_api g_mock_api;
static MockWidget g_mock_widgets[MOCK_MAX_WIDGETS];
static int32_t g_mock_widget_count;
static char g_mock_rows[MOCK_MAX_ROWS][128];
static int32_t g_mock_row_count;
static MockFsNode g_mock_fs[MOCK_FS_MAX];
static int32_t g_mock_fs_count;
static MockFsNode g_mock_shared[MOCK_FS_MAX];
static int32_t g_mock_shared_count;
static bool g_mock_storage_ok = true;
static bool g_mock_shared_ok = true;
static bool g_mock_tasks = false;
static int64_t g_mock_epoch = 1765000000;
static int32_t g_mock_notify_count;
static int32_t g_mock_vibrate_count;
static int32_t g_mock_toast_count;
static char g_mock_last_notify[128];
static int32_t g_mock_canvas_commits;
static int32_t g_mock_refreshes;
static int32_t g_mock_exit_code = -1;
static int32_t g_mock_failures;
static mos_reading_context_t g_mock_reading_context;
static uint32_t g_mock_reading_revision;
static mos_intent_t g_mock_intent_payload;
static uint32_t g_mock_intent_id;
static uint32_t g_mock_intent_action;
static uint32_t g_mock_intent_state;
static uint32_t g_mock_intent_next_id;
static bool g_mock_intent_last_valid;
static uint32_t g_mock_intent_last_id;
static uint32_t g_mock_intent_last_action;
static uint32_t g_mock_intent_last_outcome;
static char g_mock_intent_detail[48];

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
} MockAudioTrack;

typedef struct {
    uint32_t count, index;
    char paths[MOS_AUDIO_QUEUE_MAX_ENTRIES][MOS_AUDIO_QUEUE_PATH_MAX + 1];
    char titles[MOS_AUDIO_QUEUE_MAX_ENTRIES][MOS_AUDIO_QUEUE_TITLE_MAX + 1];
} MockAudioQueue;

typedef struct {
    MockAudioTrack active;
    MockAudioTrack remembered;
    MockAudioQueue music_queue, book_queue;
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
} MockAudioState;

static MockAudioState g_mock_audio;

/* Deterministic microphone capture state (P1-04): start/info/pause/stop, a
 * WAV byte clock (elapsed_ms * 32 bytes) and scripted storage failures. Paths
 * containing "nosd" fail IO, "full" IO, "denied" DENIED, "busy" BUSY, ".err"
 * starts then stops as ERROR "storage write failed". */
typedef struct {
    int state;
    char path[MOS_MICROPHONE_PATH_MAX + 1];
    uint32_t elapsed_ms;
    uint32_t level;
    uint32_t flags;
    char error[MOS_MICROPHONE_ERROR_MAX + 1];
    bool active;
} MockMicState;

static MockMicState g_mock_mic;

typedef struct {
    int32_t node;
    int64_t pos;
    bool used;
} MockHandle;

#define MOCK_SETTINGS_MAX 24
typedef struct {
    char key[40];
    char value[48];
} MockSetting;

static MockSetting g_mock_settings[MOCK_SETTINGS_MAX];
static int32_t g_mock_setting_count;

static MockHandle g_mock_handles[MOCK_FS_HANDLES];

/* ------------------------------------------------------------- assertions */

static void MockCheck(bool ok, const char* what) {
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) {
        ++g_mock_failures;
    }
}

static int MockFailures(void) {
    return g_mock_failures;
}

/* -------------------------------------------------------------------- fs */

static void MockFsClear(void) {
    g_mock_fs_count = 0;
    g_mock_shared_count = 0;
    g_mock_storage_ok = true;
    g_mock_shared_ok = true;
}

static void MockFsAdd(const char* path, bool dir, const char* text) {
    if (path == NULL) return;
    /* Fixture setup replaces a path just as writing a real file does. Keep
     * one node per path, including when the fixture table is already full. */
    MockFsNode* n = NULL;
    for (int32_t i = 0; i < g_mock_fs_count; ++i) {
        if (strcmp(g_mock_fs[i].path, path) == 0) { n = &g_mock_fs[i]; break; }
    }
    if (n == NULL) {
        if (g_mock_fs_count >= MOCK_FS_MAX) return;
        n = &g_mock_fs[g_mock_fs_count++];
    }
    memset(n, 0, sizeof(*n));
    snprintf(n->path, sizeof(n->path), "%s", path);
    n->dir = dir;
    if (!dir && text != NULL) {
        snprintf(n->data, sizeof(n->data), "%s", text);
        n->size = (int64_t)strlen(n->data);
    }
}

static void MockFsAddFile(const char* path, const char* text) {
    MockFsAdd(path, false, text);
}

static void MockFsAddDir(const char* path) {
    MockFsAdd(path, true, NULL);
}

static void MockSharedAddFile(const char* path, const char* text) {
    if (g_mock_shared_count >= MOCK_FS_MAX) {
        return;
    }
    MockFsNode* n = &g_mock_shared[g_mock_shared_count++];
    memset(n, 0, sizeof(*n));
    snprintf(n->path, sizeof(n->path), "%s", path);
    n->dir = false;
    snprintf(n->data, sizeof(n->data), "%s", text != NULL ? text : "");
    n->size = (int64_t)strlen(n->data);
}

static void MockSetEpoch(int64_t seconds) {
    g_mock_epoch = seconds;
}

static void MockAdvanceSeconds(int64_t seconds) {
    g_mock_epoch += seconds;
}

static void MockSetTasks(bool enabled) {
    g_mock_tasks = enabled;
}

static void MockSetStorage(bool ok) {
    g_mock_storage_ok = ok;
}

/* --------------------------------------------------------------- widgets */

static void MockReset(int32_t width, int32_t height, mos_caps_t caps, const char* language) {
    memset(&g_mock_api, 0, sizeof(g_mock_api));
    memset(g_mock_widgets, 0, sizeof(g_mock_widgets));
    memset(g_mock_handles, 0, sizeof(g_mock_handles));
    g_mock_widget_count = 0;
    g_mock_row_count = 0;
    g_mock_setting_count = 0;
    g_mock_fs_count = 0;
    g_mock_shared_count = 0;
    g_mock_storage_ok = true;
    g_mock_shared_ok = true;
    g_mock_notify_count = 0;
    g_mock_vibrate_count = 0;
    g_mock_toast_count = 0;
    g_mock_canvas_commits = 0;
    g_mock_refreshes = 0;
    g_mock_exit_code = -1;
    g_mock_tasks = false;
    g_mock_epoch = 1765000000;
    memset(&g_mock_reading_context, 0, sizeof(g_mock_reading_context));
    g_mock_reading_revision = 0;
    memset(&g_mock_audio, 0, sizeof(g_mock_audio));
    g_mock_audio.active.route = MOS_AUDIO_ROUTE_LOCAL;
    g_mock_audio.active.volume = 70;
    g_mock_audio.revision = 1;
    memset(&g_mock_mic, 0, sizeof(g_mock_mic));
    g_mock_mic.state = MOS_MICROPHONE_IDLE;
    memset(&g_mock_intent_payload, 0, sizeof(g_mock_intent_payload));
    g_mock_intent_id = 0;
    g_mock_intent_action = 0;
    g_mock_intent_state = MOS_INTENT_STATE_IDLE;
    g_mock_intent_next_id = 0;
    g_mock_intent_last_valid = false;
    g_mock_intent_last_id = 0;
    g_mock_intent_last_action = 0;
    g_mock_intent_last_outcome = 0;
    g_mock_intent_detail[0] = '\0';
    g_mock_api.abi_version = MOS_ABI_VERSION;
    g_mock_api.struct_size = (uint32_t)sizeof(struct mos_api);
    g_mock_api.caps = caps != 0 ? caps : (MOS_CAP_UI | MOS_CAP_CANVAS | MOS_CAP_FONTS |
                                          MOS_CAP_TOUCH | MOS_CAP_KEYBOARD | MOS_CAP_STORAGE |
                                          MOS_CAP_SHARED_FS | MOS_CAP_NOTIFY | MOS_CAP_DIALOGS |
                                          MOS_CAP_TASKS | MOS_CAP_POWER | MOS_CAP_READING_CONTEXT |
                                          MOS_CAP_INTENTS | MOS_CAP_INTENT_NOTE_HANDOFF | MOS_CAP_FILE_EXCLUSIVE |
                                          MOS_CAP_AUDIO |
                                          MOS_CAP_AUDIO_SESSION | MOS_CAP_AUDIO_QUEUE | MOS_CAP_LOCAL_TIME |
                                          MOS_CAP_MICROPHONE);
    g_mock_api.language = language != NULL ? language : "en-US";
    g_mock_api.width = width;
    g_mock_api.height = height;
    g_mock_api.host_context = NULL;
}

static struct mos_api* MockApi(void) {
    return &g_mock_api;
}

static char* MockArgv0(void) {
    return (char*)&g_mock_api;
}

static MockWidget* MockWidgetAt(int32_t index) {
    if (index < 0 || index >= g_mock_widget_count) {
        return NULL;
    }
    return &g_mock_widgets[index];
}

static int32_t MockWidgetCount(void) {
    return g_mock_widget_count;
}

static MockWidget* MockNewWidget(const char* kind, mos_rect_t rect, const char* text,
                                 mos_event_cb cb, void* ctx) {
    if (g_mock_widget_count >= MOCK_MAX_WIDGETS) {
        return NULL;
    }
    MockWidget* w = &g_mock_widgets[g_mock_widget_count];
    memset(w, 0, sizeof(*w));
    snprintf(w->kind, sizeof(w->kind), "%s", kind);
    if (text != NULL) {
        snprintf(w->text, sizeof(w->text), "%s", text);
    }
    w->rect = rect;
    w->cb = cb;
    w->context = ctx;
    w->visible = true;
    w->enabled = true;
    w->font_size = 20;
    w->id = g_mock_widget_count;
    ++g_mock_widget_count;
    return w;
}

static MockWidget* MockFindVisible(const char* kind, const char* text) {
    for (int32_t i = g_mock_widget_count - 1; i >= 0; --i) {
        MockWidget* w = &g_mock_widgets[i];
        if (strcmp(w->kind, kind) != 0 || !w->visible) {
            continue;
        }
        if (text == NULL || strcmp(w->text, text) == 0) {
            return w;
        }
    }
    return NULL;
}

static MockWidget* MockButton(const char* text) {
    return MockFindVisible("button", text);
}

/* Taps the visible button whose text matches; returns false when absent. */
static bool MockTap(const char* text) {
    MockWidget* w = MockButton(text);
    if (w == NULL || w->cb == NULL) {
        printf("  tap \"%s\": button not found\n", text);
        return false;
    }
    w->cb(w, MOS_EVENT_CLICK, NULL, w->context);
    return true;
}

static bool MockTapWidget(MockWidget* w) {
    if (w == NULL || w->cb == NULL) {
        return false;
    }
    w->cb(w, MOS_EVENT_CLICK, NULL, w->context);
    return true;
}

static bool MockTapRow(int32_t row) {
    MockWidget* list = MockFindVisible("list", NULL);
    if (list == NULL || list->cb == NULL) {
        return false;
    }
    int32_t index = row;
    list->cb(list, MOS_EVENT_CLICK, &index, list->context);
    return true;
}

static bool MockTouch(void* canvas, int32_t x, int32_t y, mos_touch_phase_t phase) {
    MockWidget* w = (MockWidget*)canvas;
    if (w == NULL || w->cb == NULL) {
        return false;
    }
    mos_touch_event_t event;
    memset(&event, 0, sizeof(event));
    event.x = x;
    event.y = y;
    event.start_x = x;
    event.start_y = y;
    event.fingers = 1;
    event.phase = phase;
    event.time_ms = 0;
    w->cb(w, MOS_EVENT_TOUCH, &event, w->context);
    return true;
}

static void MockSetText(MockWidget* w, const char* text) {
    if (w != NULL && text != NULL) {
        snprintf(w->text, sizeof(w->text), "%s", text);
    }
}

/* ------------------------------------------------------------ api: ui */

static void* MockRoot(void* host) {
    (void)host;
    return (void*)1;
}

static void* MockLabel(void* host, void* parent, mos_rect_t r, const char* text) {
    (void)host;
    (void)parent;
    return MockNewWidget("label", r, text, NULL, NULL);
}

static void* MockButtonNew(void* host, void* parent, mos_rect_t r, const char* text,
                           mos_event_cb cb, void* ctx) {
    (void)host;
    (void)parent;
    return MockNewWidget("button", r, text, cb, ctx);
}

static void* MockTextArea(void* host, void* parent, mos_rect_t r, const char* text, uint32_t max,
                          mos_event_cb cb, void* ctx) {
    (void)host;
    (void)parent;
    (void)max;
    return MockNewWidget("text_area", r, text, cb, ctx);
}

static void* MockList(void* host, void* parent, mos_rect_t r, mos_event_cb cb, void* ctx) {
    (void)host;
    (void)parent;
    g_mock_row_count = 0;
    return MockNewWidget("list", r, "", cb, ctx);
}

static int32_t MockListRowAdd(void* host, void* list, const char* text) {
    (void)host;
    MockWidget* w = (MockWidget*)list;
    if (w == NULL) {
        return MOS_ERR_INVALID;
    }
    if (g_mock_row_count >= MOCK_MAX_ROWS) {
        return MOS_ERR_NOMEM;
    }
    snprintf(g_mock_rows[g_mock_row_count], sizeof(g_mock_rows[0]), "%s", text != NULL ? text : "");
    return g_mock_row_count++;
}

static void* MockImage(void* host, void* parent, mos_rect_t r, const mos_bitmap_t* bmp) {
    (void)host;
    (void)parent;
    (void)bmp;
    return MockNewWidget("image", r, "", NULL, NULL);
}

static void* MockCanvas(void* host, void* parent, mos_rect_t r, mos_event_cb cb, void* ctx) {
    (void)host;
    (void)parent;
    return MockNewWidget("canvas", r, "", cb, ctx);
}

static void MockSetTextFn(void* host, void* widget, const char* text) {
    (void)host;
    MockSetText((MockWidget*)widget, text);
}

static const char* MockGetText(void* host, void* widget) {
    (void)host;
    MockWidget* w = (MockWidget*)widget;
    return w != NULL ? w->text : "";
}

static void MockSetStyle(void* host, void* widget, const mos_style_t* style) {
    (void)host;
    MockWidget* w = (MockWidget*)widget;
    if (w == NULL || style == NULL) {
        return;
    }
    if (style->font_size > 0) {
        w->font_size = style->font_size;
    }
    w->filled = style->filled;
}

static void MockSetEnabled(void* host, void* widget, bool enabled) {
    (void)host;
    MockWidget* w = (MockWidget*)widget;
    if (w != NULL) {
        w->enabled = enabled;
    }
}

static void MockSetVisible(void* host, void* widget, bool visible) {
    (void)host;
    MockWidget* w = (MockWidget*)widget;
    if (w != NULL) {
        w->visible = visible;
    }
}

static void MockSetRect(void* host, void* widget, mos_rect_t r) {
    (void)host;
    MockWidget* w = (MockWidget*)widget;
    if (w != NULL) {
        w->rect = r;
    }
}

static void MockClear(void* host, void* widget) {
    (void)host;
    MockWidget* w = (MockWidget*)widget;
    if (w != NULL && strcmp(w->kind, "list") == 0) {
        g_mock_row_count = 0;
    }
}

static void MockDestroy(void* host, void* widget) {
    (void)host;
    MockWidget* w = (MockWidget*)widget;
    if (w != NULL) {
        w->visible = false;
    }
}

static void MockInvalidate(void* host, void* widget) {
    (void)host;
    (void)widget;
}

static int32_t MockGetCursor(void* host, void* widget) {
    (void)host;
    (void)widget;
    return 0;
}

static void MockSetCursor(void* host, void* widget, int32_t offset) {
    (void)host;
    (void)widget;
    (void)offset;
}

static void MockInsertText(void* host, void* widget, int32_t offset, const char* text) {
    (void)host;
    (void)widget;
    (void)offset;
    (void)text;
}

static void MockReplaceText(void* host, void* widget, int32_t start, int32_t end,
                            const char* text) {
    (void)host;
    (void)start;
    (void)end;
    MockSetText((MockWidget*)widget, text);
}

static void MockFocus(void* host, void* widget) {
    (void)host;
    (void)widget;
}

static void MockShowKeyboard(void* host, void* widget, bool show) {
    (void)host;
    (void)widget;
    (void)show;
}

static void MockDialogMessage(void* host, const char* title, const char* text, mos_event_cb cb,
                              void* ctx) {
    (void)host;
    (void)title;
    (void)text;
    (void)cb;
    (void)ctx;
}

static void MockDialogConfirm(void* host, const char* title, const char* text, mos_event_cb cb,
                              void* ctx) {
    (void)host;
    (void)title;
    (void)text;
    (void)cb;
    (void)ctx;
}

static void MockToast(void* host, const char* text) {
    (void)host;
    (void)text;
    ++g_mock_toast_count;
}

/* ---------------------------------------------------------- api: text */

static const void* MockFontLoad(void* host, const char* name, int32_t size) {
    (void)host;
    (void)name;
    (void)size;
    return (const void*)1;
}

static void MockFontFree(void* host, const void* font) {
    (void)host;
    (void)font;
}

static void MockTextMeasure(void* host, const void* font, const char* text, int32_t max_width,
                            int32_t* w, int32_t* h) {
    (void)host;
    (void)font;
    int32_t len = 0;
    if (text != NULL) {
        len = (int32_t)strlen(text);
    }
    if (w != NULL) {
        *w = len * 10;
        if (max_width > 0 && *w > max_width) {
            *w = max_width;
        }
    }
    if (h != NULL) {
        *h = 20;
    }
}

/* Greedy word wrap at 10 px per byte, enough to paginate text in tests. */
static int32_t MockTextWrap(void* host, const void* font, const char* text, int32_t width,
                            int32_t* offsets, int32_t max_lines) {
    (void)host;
    (void)font;
    if (text == NULL || offsets == NULL || max_lines <= 0) {
        return 0;
    }
    int32_t per_line = width / 10;
    if (per_line < 1) {
        per_line = 1;
    }
    int32_t len = (int32_t)strlen(text);
    int32_t lines = 0;
    int32_t pos = 0;
    while (pos < len && lines < max_lines) {
        offsets[lines++] = pos;
        int32_t end = pos + per_line;
        /* A hard newline always ends the line, before any width wrapping. */
        int32_t newline = -1;
        int32_t limit = end < len ? end : len;
        for (int32_t i = pos; i < limit; ++i) {
            if (text[i] == '\n') {
                newline = i;
                break;
            }
        }
        if (newline >= 0) {
            pos = newline + 1;
            continue;
        }
        if (end >= len) {
            pos = len;
            break;
        }
        int32_t cut = end;
        while (cut > pos && text[cut] != ' ' && text[cut] != '\n') {
            --cut;
        }
        if (cut <= pos) {
            cut = end;
        }
        while (cut < len && text[cut] == ' ') {
            ++cut;
        }
        if (cut < len && text[cut] == '\n') {
            ++cut;
        }
        pos = cut;
    }
    return lines;
}

/* --------------------------------------------------------- api: canvas */

static void MockCanvasClear(void* host, void* canvas, uint8_t level) {
    (void)host;
    (void)canvas;
    (void)level;
}

static void MockCanvasPixel(void* host, void* canvas, int32_t x, int32_t y, uint8_t level) {
    (void)host;
    (void)canvas;
    (void)x;
    (void)y;
    (void)level;
}

static void MockCanvasLine(void* host, void* canvas, int32_t x0, int32_t y0, int32_t x1,
                           int32_t y1, uint8_t level) {
    (void)host;
    (void)canvas;
    (void)x0;
    (void)y0;
    (void)x1;
    (void)y1;
    (void)level;
}

static void MockCanvasRect(void* host, void* canvas, mos_rect_t r, uint8_t level, int32_t t,
                           bool fill) {
    (void)host;
    (void)canvas;
    (void)r;
    (void)level;
    (void)t;
    (void)fill;
}

static void MockCanvasText(void* host, void* canvas, const void* font, int32_t x, int32_t y,
                           const char* text, uint8_t level) {
    (void)host;
    (void)canvas;
    (void)font;
    (void)x;
    (void)y;
    (void)text;
    (void)level;
}

static void MockCanvasBlit(void* host, void* canvas, const mos_bitmap_t* bmp, int32_t x, int32_t y,
                           uint8_t threshold) {
    (void)host;
    (void)canvas;
    (void)bmp;
    (void)x;
    (void)y;
    (void)threshold;
}

static void MockCanvasCommit(void* host, void* canvas) {
    (void)host;
    (void)canvas;
    ++g_mock_canvas_commits;
}

/* -------------------------------------------------------- api: storage */

static MockFsNode* MockFindNode(MockFsNode* nodes, int32_t count, const char* path) {
    for (int32_t i = 0; i < count; ++i) {
        if (strcmp(nodes[i].path, path) == 0) {
            return &nodes[i];
        }
    }
    return NULL;
}

static bool MockChildName(const char* full, const char* dir, char* name, size_t cap) {
    size_t dir_len = strlen(dir);
    if (dir_len > 0) {
        if (strncmp(full, dir, dir_len) != 0 || full[dir_len] != '/') {
            return false;
        }
        const char* rest = full + dir_len + 1;
        if (*rest == '\0' || strchr(rest, '/') != NULL) {
            return false;
        }
        snprintf(name, cap, "%s", rest);
        return true;
    }
    if (strchr(full, '/') != NULL) {
        return false;
    }
    snprintf(name, cap, "%s", full);
    return true;
}

static int32_t MockDirList(void* host, const char* path, void* out, uint32_t max_bytes) {
    (void)host;
    if (!g_mock_storage_ok) {
        return MOS_ERR_IO;
    }
    if (out == NULL || max_bytes < 4) {
        return MOS_ERR_INVALID;
    }
    char* buffer = (char*)out;
    const char* dir = path != NULL ? path : "";
    uint32_t used = 0;
    bool first = true;
    buffer[used++] = '[';
    buffer[used] = '\0';
    for (int32_t i = 0; i < g_mock_fs_count; ++i) {
        char name[96];
        if (!MockChildName(g_mock_fs[i].path, dir, name, sizeof(name))) {
            continue;
        }
        char entry[256];
        int n = snprintf(entry, sizeof(entry), "%s{\"name\":\"%s\",\"dir\":%s,\"size\":%lld}",
                         first ? "" : ",", name, g_mock_fs[i].dir ? "true" : "false",
                         (long long)(g_mock_fs[i].dir ? 0 : g_mock_fs[i].size));
        if (n < 0 || used + (uint32_t)n + 2 > max_bytes) {
            buffer[max_bytes - 1] = '\0';
            return MOS_ERR_NOMEM;
        }
        memcpy(buffer + used, entry, (size_t)n);
        used += (uint32_t)n;
        buffer[used] = '\0';
        first = false;
    }
    buffer[used++] = ']';
    buffer[used] = '\0';
    return (int32_t)used;
}

static void* MockFileOpen(void* host, const char* path, uint32_t flags) {
    (void)host;
    if (!g_mock_storage_ok || path == NULL) {
        return NULL;
    }
    MockFsNode* node = MockFindNode(g_mock_fs, g_mock_fs_count, path);
    if ((flags & MOS_FILE_EXCLUSIVE) &&
        (node || flags != (MOS_FILE_WRITE | MOS_FILE_CREATE | MOS_FILE_EXCLUSIVE))) return NULL;
    if (node == NULL && (flags & MOS_FILE_CREATE) != 0 &&
        g_mock_fs_count < MOCK_FS_MAX) {
        node = &g_mock_fs[g_mock_fs_count++];
        memset(node, 0, sizeof(*node));
        snprintf(node->path, sizeof(node->path), "%s", path);
        node->dir = false;
        node->size = 0;
    }
    if (node == NULL || node->dir) {
        return NULL;
    }
    if ((flags & MOS_FILE_TRUNCATE) != 0 ||
        ((flags & (MOS_FILE_WRITE | MOS_FILE_CREATE)) ==
             (MOS_FILE_WRITE | MOS_FILE_CREATE) &&
         (flags & MOS_FILE_READ) == 0)) {
        node->size = 0;
        node->data[0] = '\0';
    }
    for (int32_t i = 0; i < MOCK_FS_HANDLES; ++i) {
        if (!g_mock_handles[i].used) {
            g_mock_handles[i].used = true;
            g_mock_handles[i].node = (int32_t)(node - g_mock_fs);
            g_mock_handles[i].pos = (flags & MOS_FILE_APPEND) ? node->size : 0;
            return &g_mock_handles[i];
        }
    }
    return NULL;
}

static int32_t MockFileRead(void* host, void* file, void* buffer, uint32_t bytes) {
    (void)host;
    MockHandle* h = (MockHandle*)file;
    if (h == NULL || !h->used) {
        return -1;
    }
    MockFsNode* node = &g_mock_fs[h->node];
    int64_t left = node->size - h->pos;
    if (left < 0) {
        left = 0;
    }
    int32_t n = (int32_t)(left < (int64_t)bytes ? left : (int64_t)bytes);
    memcpy(buffer, node->data + h->pos, (size_t)n);
    h->pos += n;
    return n;
}

static int32_t MockFileWrite(void* host, void* file, const void* buffer, uint32_t bytes) {
    (void)host;
    MockHandle* h = (MockHandle*)file;
    if (h == NULL || !h->used || buffer == NULL || bytes == 0) {
        return bytes == 0 ? 0 : MOS_ERR_INVALID;
    }
    MockFsNode* node = &g_mock_fs[h->node];
    if (h->pos < 0 || h->pos >= MOCK_FS_DATA) {
        return MOS_ERR_IO;
    }
    size_t room = (size_t)(MOCK_FS_DATA - 1 - h->pos);
    size_t take = bytes < room ? (size_t)bytes : room;
    memcpy(node->data + h->pos, buffer, take);
    h->pos += (int64_t)take;
    if (h->pos > node->size) {
        node->size = h->pos;
        node->data[node->size] = '\0';
    }
    return (int32_t)take;
}

static int32_t MockFileSeek(void* host, void* file, int64_t offset, int whence) {
    (void)host;
    MockHandle* h = (MockHandle*)file;
    if (h == NULL || !h->used) {
        return -1;
    }
    MockFsNode* node = &g_mock_fs[h->node];
    int64_t base = whence == 0 ? 0 : (whence == 1 ? h->pos : node->size);
    h->pos = base + offset;
    if (h->pos < 0) {
        h->pos = 0;
    }
    return 0;
}

static int64_t MockFileSize(void* host, void* file) {
    (void)host;
    MockHandle* h = (MockHandle*)file;
    if (h == NULL || !h->used) {
        return 0;
    }
    return g_mock_fs[h->node].size;
}

static void MockFileClose(void* host, void* file) {
    (void)host;
    MockHandle* h = (MockHandle*)file;
    if (h != NULL) {
        h->used = false;
    }
}

static mos_result_t MockFileTruncate(void* host, const char* path, int64_t size) {
    (void)host;
    if (size < 0 || size >= MOCK_FS_DATA) {
        return MOS_ERR_INVALID;
    }
    MockFsNode* node = MockFindNode(g_mock_fs, g_mock_fs_count, path);
    if (node == NULL || node->dir) {
        return MOS_ERR_IO;
    }
    node->size = size;
    node->data[size] = '\0';
    return MOS_OK;
}

static mos_result_t MockFileRemove(void* host, const char* path) {
    (void)host;
    for (int32_t i = 0; i < g_mock_fs_count; ++i) {
        if (strcmp(g_mock_fs[i].path, path) == 0) {
            if (!g_mock_fs[i].dir) {
                memmove(&g_mock_fs[i], &g_mock_fs[i + 1],
                        (size_t)(g_mock_fs_count - i - 1) * sizeof(g_mock_fs[0]));
                --g_mock_fs_count;
                return MOS_OK;
            }
        }
    }
    return MOS_ERR_IO;
}

static mos_result_t MockFileRename(void* host, const char* from, const char* to) {
    (void)host;
    if (from == NULL || to == NULL) {
        return MOS_ERR_INVALID;
    }
    int32_t from_idx = -1;
    for (int32_t i = 0; i < g_mock_fs_count; ++i) {
        if (strcmp(g_mock_fs[i].path, from) == 0) {
            from_idx = i;
            break;
        }
    }
    if (from_idx < 0 || g_mock_fs[from_idx].dir) {
        return MOS_ERR_IO;
    }
    /* Replace an existing regular destination (safe-replace ABI parity). */
    for (int32_t i = 0; i < g_mock_fs_count; ++i) {
        if (i != from_idx && strcmp(g_mock_fs[i].path, to) == 0) {
            if (g_mock_fs[i].dir) {
                return MOS_ERR_UNSUPPORTED;
            }
            memmove(&g_mock_fs[i], &g_mock_fs[i + 1],
                    (size_t)(g_mock_fs_count - i - 1) * sizeof(g_mock_fs[0]));
            --g_mock_fs_count;
            if (i < from_idx) {
                --from_idx;
            }
            break;
        }
    }
    snprintf(g_mock_fs[from_idx].path, sizeof(g_mock_fs[from_idx].path), "%s", to);
    return MOS_OK;
}

static mos_result_t MockSharedRead(void* host, const char* path, void* buffer, uint32_t bytes,
                                   uint32_t* read) {
    (void)host;
    if (read != NULL) {
        *read = 0;
    }
    if (!g_mock_shared_ok) {
        return MOS_ERR_IO;
    }
    MockFsNode* node = MockFindNode(g_mock_shared, g_mock_shared_count, path);
    if (node == NULL) {
        return MOS_ERR_IO;
    }
    uint32_t n = (uint32_t)(node->size < (int64_t)bytes ? node->size : (int64_t)bytes);
    memcpy(buffer, node->data, n);
    if (read != NULL) {
        *read = n;
    }
    return MOS_OK;
}

/* --------------------------------------------------------- api: system */

static int64_t MockTimeEpoch(void* host) {
    (void)host;
    return g_mock_epoch;
}

static int32_t MockTimezoneOffset(void) {
    for (int32_t i = 0; i < g_mock_setting_count; ++i) {
        if (strcmp(g_mock_settings[i].key, "locale.tz_offset_min") == 0) {
            return mos_time_math_parse_offset(g_mock_settings[i].value);
        }
    }
    return 0;
}

static mos_result_t MockLocalTimeSnapshot(void* host, mos_local_time_snapshot_t* out,
                                          uint32_t out_size) {
    (void)host;
    return mos_time_math_build_snapshot(g_mock_epoch, MockTimezoneOffset(), out, out_size);
}

static int32_t MockBattery(void* host) {
    (void)host;
    return 88;
}

static void MockNotify(void* host, const char* title, const char* text) {
    (void)host;
    ++g_mock_notify_count;
    snprintf(g_mock_last_notify, sizeof(g_mock_last_notify), "%s / %s", title != NULL ? title : "",
             text != NULL ? text : "");
}

static void MockVibrate(void* host, uint32_t ms) {
    (void)host;
    (void)ms;
    ++g_mock_vibrate_count;
}

static void MockKeepAwake(void* host, bool on) {
    (void)host;
    (void)on;
}

static void MockExit(void* host, int32_t code) {
    (void)host;
    g_mock_exit_code = code;
}

static bool MockSettingGet(void* host, const char* key, char* out, uint32_t max_bytes) {
    (void)host;
    if (key == NULL || out == NULL || max_bytes == 0) {
        return false;
    }
    for (int32_t i = 0; i < g_mock_setting_count; ++i) {
        if (strcmp(g_mock_settings[i].key, key) == 0) {
            snprintf(out, max_bytes, "%s", g_mock_settings[i].value);
            return true;
        }
    }
    return false;
}

static bool MockSettingSet(void* host, const char* key, const char* value) {
    (void)host;
    if (key == NULL || value == NULL) {
        return false;
    }
    for (int32_t i = 0; i < g_mock_setting_count; ++i) {
        if (strcmp(g_mock_settings[i].key, key) == 0) {
            snprintf(g_mock_settings[i].value, sizeof(g_mock_settings[i].value), "%s", value);
            return true;
        }
    }
    if (g_mock_setting_count >= MOCK_SETTINGS_MAX) {
        return false;
    }
    MockSetting* s = &g_mock_settings[g_mock_setting_count++];
    snprintf(s->key, sizeof(s->key), "%s", key);
    snprintf(s->value, sizeof(s->value), "%s", value);
    return true;
}

static void* MockTaskSpawn(void* host, void (*fn)(void*), void* arg, const char* name,
                           uint32_t stack, int32_t priority) {
    (void)host;
    (void)arg;
    (void)name;
    (void)stack;
    (void)priority;
    if (!g_mock_tasks) {
        return NULL;
    }
    (void)fn;
    return (void*)2; /* a task was "created"; the test never runs it */
}

static void MockTaskJoin(void* host, void* task) {
    (void)host;
    (void)task;
}

static void* MockMutexCreate(void* host) {
    (void)host;
    return (void*)3;
}

static bool MockMutexLock(void* host, void* mutex, uint32_t timeout_ms) {
    (void)host;
    (void)mutex;
    (void)timeout_ms;
    return true;
}

static void MockMutexUnlock(void* host, void* mutex) {
    (void)host;
    (void)mutex;
}

static void MockSleep(void* host, uint32_t ms) {
    (void)host;
    (void)ms;
}

static int32_t MockHttp(void* host, const char* method, const char* url, const char* headers,
                        const uint8_t* body, uint32_t len,
                        void (*on_chunk)(void* ctx, const uint8_t* data, uint32_t n), void* ctx) {
    (void)host;
    (void)method;
    (void)url;
    (void)headers;
    (void)body;
    (void)len;
    (void)on_chunk;
    (void)ctx;
    return 0;
}

/* ------------------------------------------------------ api: ABI 2.1 */

static void MockDisplayRefresh(void* host, uint32_t mode) {
    (void)host;
    (void)mode;
    ++g_mock_refreshes;
}

static int32_t MockDirCreate(void* host, const char* path) {
    (void)host;
    (void)path;
    return MOS_OK;
}

static mos_result_t MockSharedReadAt(void* host, const char* path, int64_t offset, void* buffer,
                                     uint32_t bytes, uint32_t* read) {
    (void)host;
    if (read != NULL) {
        *read = 0;
    }
    if (!g_mock_shared_ok) {
        return MOS_ERR_IO;
    }
    MockFsNode* node = MockFindNode(g_mock_shared, g_mock_shared_count, path);
    if (node == NULL) {
        return MOS_ERR_IO;
    }
    if (offset < 0 || offset > node->size) {
        return MOS_ERR_INVALID;
    }
    int64_t left = node->size - offset;
    uint32_t n = (uint32_t)(left < (int64_t)bytes ? left : (int64_t)bytes);
    memcpy(buffer, node->data + offset, n);
    if (read != NULL) {
        *read = n;
    }
    return MOS_OK;
}

static bool MockSecretSet(void* host, const char* key, const char* value) {
    (void)host;
    (void)key;
    (void)value;
    return true;
}

static bool MockSecretGet(void* host, const char* key, char* out, uint32_t max_bytes) {
    (void)host;
    (void)key;
    (void)out;
    (void)max_bytes;
    return false;
}

static bool MockSecretRemove(void* host, const char* key) {
    (void)host;
    (void)key;
    return true;
}

static int32_t MockFontCount(void* host) {
    (void)host;
    return 1;
}

static const char* MockFontName(void* host, int32_t index) {
    (void)host;
    return index == 0 ? "Default" : NULL;
}

static bool MockFontAvailable(void* host, const char* name) {
    (void)host;
    (void)name;
    return name == NULL || name[0] == '\0' || strcmp(name, "Default") == 0;
}

static int32_t MockHttpEx(void* host, const char* method, const char* url, const char* headers,
                          const uint8_t* body, uint32_t len, uint32_t timeout_ms,
                          int32_t* status_out,
                          void (*on_chunk)(void* ctx, const uint8_t* data, uint32_t n), void* ctx) {
    (void)host;
    (void)method;
    (void)url;
    (void)headers;
    (void)body;
    (void)len;
    (void)timeout_ms;
    (void)on_chunk;
    (void)ctx;
    if (status_out != NULL) {
        *status_out = 200;
    }
    return 0;
}

static mos_result_t MockReadingContextGet(void* host, mos_reading_context_t* out,
                                          uint32_t out_size) {
    (void)host;
    if (out == NULL || out_size < (uint32_t)sizeof(mos_reading_context_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_READING_CONTEXT_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_reading_context_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    memcpy(out, &g_mock_reading_context, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_READING_CONTEXT_VERSION;
    out->revision = g_mock_reading_revision;
    out->reserved = 0;
    return MOS_OK;
}

/* Tests may seed a deterministic snapshot (NULL clears it); revision advances. */
static void MockReadingContextSet(const mos_reading_context_t* snapshot) {
    memset(&g_mock_reading_context, 0, sizeof(g_mock_reading_context));
    if (snapshot != NULL) {
        memcpy(&g_mock_reading_context, snapshot, sizeof(g_mock_reading_context));
    }
    g_mock_reading_context.struct_size = (uint32_t)sizeof(g_mock_reading_context);
    g_mock_reading_context.version = MOS_READING_CONTEXT_VERSION;
    ++g_mock_reading_revision;
}

static bool MockIntentDateValid(const char* date) {
    if (date == NULL || strlen(date) != 10) return false;
    for (int i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) {
            if (date[i] != '-') return false;
        } else if (date[i] < '0' || date[i] > '9') {
            return false;
        }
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

static bool MockIntentUserPath(const char* path) {
    if (path == NULL) return false;
    const size_t len = strlen(path);
    if (len == 0 || strncmp(path, "user/", 5) != 0 || path[4] == '\0' ||
        path[len - 1] == '/') return false;
    const char* seg = path + 5;
    for (size_t i = 5; i <= len; ++i) {
        char c = path[i];
        if (c == '/' || c == '\0') {
            const size_t n = (size_t)((path + i) - seg);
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

static bool MockIntentNotebookPath(const char* path) {
    static const char kPrefix[] = "user/notes/";
    const size_t prefix_len = sizeof(kPrefix) - 1;
    if (path == NULL || !MockIntentUserPath(path) ||
        strncmp(path, kPrefix, prefix_len) != 0) return false;
    const size_t len = strlen(path);
    if (len <= prefix_len + 3) return false;
    if (strcmp(path + len - 3, ".md") != 0) return false;
    const char* leaf = strrchr(path, '/');
    return leaf != NULL && strlen(leaf + 1) > 3;
}

static mos_result_t MockIntentSubmit(void* host, const mos_intent_t* intent,
                                     uint32_t intent_size, uint32_t* request_id_out) {
    (void)host;
    if (request_id_out == NULL || intent == NULL || intent_size < (uint32_t)sizeof(mos_intent_t) ||
        intent->struct_size != (uint32_t)sizeof(mos_intent_t) ||
        intent_size != (uint32_t)sizeof(mos_intent_t)) {
        return MOS_ERR_INVALID;
    }
    if (g_mock_intent_state == MOS_INTENT_STATE_PENDING) return MOS_ERR_BUSY;
    if (intent->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (intent->action < MOS_INTENT_OPEN_DAILY_NOTE ||
        intent->action > MOS_INTENT_EDIT_DAILY_NOTE) {
        return MOS_ERR_UNSUPPORTED;
    }
    if ((intent->flags & ~(uint32_t)(MOS_INTENT_FLAG_HAS_SOURCE |
                                     MOS_INTENT_FLAG_CREATE_NEW |
                                     MOS_INTENT_FLAG_RETURN_TO_ORIGIN)) != 0 ||
        intent->reserved0 != 0) {
        return MOS_ERR_INVALID;
    }
    if ((intent->flags & MOS_INTENT_FLAG_CREATE_NEW) != 0 &&
        intent->action != MOS_INTENT_EDIT_NOTE) return MOS_ERR_INVALID;
    if ((intent->flags & MOS_INTENT_FLAG_RETURN_TO_ORIGIN) != 0 &&
        intent->action != MOS_INTENT_EDIT_NOTE &&
        intent->action != MOS_INTENT_EDIT_DAILY_NOTE) return MOS_ERR_INVALID;
    if (intent->action == MOS_INTENT_EDIT_NOTE) {
        if (!MockIntentNotebookPath(intent->path)) return MOS_ERR_INVALID;
    } else if (intent->action == MOS_INTENT_EDIT_DAILY_NOTE) {
        if (!MockIntentDateValid(intent->date)) return MOS_ERR_INVALID;
    }
    ++g_mock_intent_next_id;
    if (g_mock_intent_next_id == 0) g_mock_intent_next_id = 1;
    g_mock_intent_id = g_mock_intent_next_id;
    g_mock_intent_action = intent->action;
    g_mock_intent_payload = *intent;
    g_mock_intent_payload.struct_size = (uint32_t)sizeof(mos_intent_t);
    g_mock_intent_payload.version = MOS_INTENT_VERSION;
    g_mock_intent_state = MOS_INTENT_STATE_PENDING;
    snprintf(g_mock_intent_detail, sizeof(g_mock_intent_detail), "pending");
    g_mock_intent_last_valid = false;
    *request_id_out = g_mock_intent_id;
    return MOS_OK;
}

static mos_result_t MockIntentStatus(void* host, mos_intent_result_t* out,
                                     uint32_t out_size) {
    (void)host;
    if (out == NULL || out_size < (uint32_t)sizeof(mos_intent_result_t)) return MOS_ERR_INVALID;
    if (out->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_intent_result_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_INTENT_VERSION;
    if (g_mock_intent_state == MOS_INTENT_STATE_PENDING) {
        out->request_id = g_mock_intent_id;
        out->action = g_mock_intent_action;
        out->state = MOS_INTENT_STATE_PENDING;
        out->outcome = MOS_INTENT_OUTCOME_NONE;
    } else if (g_mock_intent_last_valid) {
        out->request_id = g_mock_intent_last_id;
        out->action = g_mock_intent_last_action;
        out->state = MOS_INTENT_STATE_DONE;
        out->outcome = g_mock_intent_last_outcome;
    } else {
        out->state = MOS_INTENT_STATE_IDLE;
        out->outcome = MOS_INTENT_OUTCOME_NONE;
    }
    snprintf(out->detail, sizeof(out->detail), "%s", g_mock_intent_detail);
    return MOS_OK;
}

static mos_result_t MockIntentTake(void* host, uint32_t request_id, mos_intent_t* out,
                                   uint32_t out_size) {
    (void)host;
    if (out == NULL || out_size < (uint32_t)sizeof(mos_intent_t)) return MOS_ERR_INVALID;
    if (out->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_intent_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    if (g_mock_intent_state != MOS_INTENT_STATE_PENDING ||
        request_id != g_mock_intent_id) {
        return MOS_ERR_INVALID;
    }
    return MOS_ERR_DENIED; /* mock foreground app is a source, not a handler */
}

static mos_result_t MockIntentFinish(void* host, uint32_t request_id, uint32_t outcome) {
    (void)host;
    if (outcome == MOS_INTENT_OUTCOME_NONE || outcome > MOS_INTENT_OUTCOME_FAILED) {
        return MOS_ERR_INVALID;
    }
    if (g_mock_intent_state != MOS_INTENT_STATE_PENDING ||
        request_id != g_mock_intent_id) {
        return MOS_ERR_INVALID;
    }
    return MOS_ERR_DENIED;
}

/* Test helpers: complete the pending request as the (mock) handling owner. */
static bool MockIntentComplete(uint32_t outcome) {
    if (g_mock_intent_state != MOS_INTENT_STATE_PENDING ||
        outcome == MOS_INTENT_OUTCOME_NONE || outcome > MOS_INTENT_OUTCOME_FAILED) {
        return false;
    }
    g_mock_intent_last_valid = true;
    g_mock_intent_last_id = g_mock_intent_id;
    g_mock_intent_last_action = g_mock_intent_action;
    g_mock_intent_last_outcome = outcome;
    g_mock_intent_state = MOS_INTENT_STATE_DONE;
    snprintf(g_mock_intent_detail, sizeof(g_mock_intent_detail), "%s",
             outcome == MOS_INTENT_OUTCOME_OK ? "Done" : "Cancelled");
    return true;
}

static const mos_intent_t* MockIntentLastPayload(void) {
    return &g_mock_intent_payload;
}

/* ------------------------------------------------------- api: audio */
static void MockAudioBump(void) {
    if (++g_mock_audio.revision == 0) ++g_mock_audio.revision;
}

static bool MockAudioTextOk(const char* text, size_t max_content) {
    if (text == NULL) return false;
    size_t n = 0;
    while (text[n] != '\0') {
        if (++n > max_content) return false;
    }
    return true;
}

static void MockAudioTitleFromPath(const char* path, char* out, size_t cap) {
    const char* base = path != NULL ? path : "";
    const char* slash = strrchr(base, '/');
    if (slash != NULL) base = slash + 1;
    size_t n = 0;
    while (base[n] != '\0' && n + 1 < cap) ++n;
    memcpy(out, base, n);
    out[n] = '\0';
}

static MockAudioQueue* MockAudioQueueFor(uint32_t source) {
    if (source == MOS_AUDIO_SOURCE_MUSIC) return &g_mock_audio.music_queue;
    if (source == MOS_AUDIO_SOURCE_BOOK) return &g_mock_audio.book_queue;
    return NULL;
}

/* Activate owned queue entry `index` with the remembered-Music/observed-error
 * rules shared with the simulator and logger host. */
static bool MockAudioActivateEntry(uint32_t source, uint32_t index) {
    MockAudioQueue* q = MockAudioQueueFor(source);
    if (q == NULL || index >= q->count) return false;
    char path[MOS_AUDIO_SESSION_PATH_MAX + 1];
    char title[MOS_AUDIO_SESSION_TITLE_MAX + 1];
    snprintf(path, sizeof(path), "%s", q->paths[index]);
    snprintf(title, sizeof(title), "%s", q->titles[index]);
    if (g_mock_audio.active.source == MOS_AUDIO_SOURCE_MUSIC && source != MOS_AUDIO_SOURCE_MUSIC) {
        g_mock_audio.remembered = g_mock_audio.active;
        g_mock_audio.music_available = true;
    } else if (source == MOS_AUDIO_SOURCE_MUSIC) {
        memset(&g_mock_audio.remembered, 0, sizeof(g_mock_audio.remembered));
        g_mock_audio.music_available = false;
    }
    MockAudioTrack next;
    memset(&next, 0, sizeof(next));
    next.source = source;
    next.state = MOS_AUDIO_PLAYBACK_PLAYING;
    next.route = g_mock_audio.active.route;
    next.volume = g_mock_audio.active.volume;
    snprintf(next.path, sizeof(next.path), "%s", path);
    snprintf(next.title, sizeof(next.title), "%s", title);
    g_mock_audio.active = next;
    snprintf(g_mock_audio.track, sizeof(g_mock_audio.track), "%s", path);
    g_mock_audio.loop_on = false;
    g_mock_audio.loop_start_ms = 0;
    q->index = index;
    g_mock_audio.obs_ready = false;
    g_mock_audio.obs_error = strstr(path, ".bad") != NULL || strstr(path, "bad.mp3") != NULL;
    snprintf(g_mock_audio.obs_error_text, sizeof(g_mock_audio.obs_error_text), "%s",
             g_mock_audio.obs_error ? "cannot open MP3" : "");
    MockAudioBump();
    return true;
}

static int32_t MockAudioStart(const char* path, const char* title, uint32_t source,
                              uint32_t flags) {
    if (path == NULL || path[0] == '\0' || source < MOS_AUDIO_SOURCE_MUSIC ||
        source > MOS_AUDIO_SOURCE_VOICE ||
        (flags & ~(uint32_t)MOS_AUDIO_LOOP) != 0 ||
        !MockAudioTextOk(path, MOS_AUDIO_SESSION_PATH_MAX)) {
        return MOS_ERR_INVALID;
    }
    char derived[MOS_AUDIO_SESSION_TITLE_MAX + 1];
    const char* effective = title;
    if (effective == NULL || effective[0] == '\0') {
        MockAudioTitleFromPath(path, derived, sizeof(derived));
        effective = derived;
    }
    if (!MockAudioTextOk(effective, MOS_AUDIO_SESSION_TITLE_MAX)) {
        return MOS_ERR_INVALID;
    }
    if (g_mock_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (g_mock_audio.active.source == MOS_AUDIO_SOURCE_MUSIC &&
        source != MOS_AUDIO_SOURCE_MUSIC) {
        g_mock_audio.remembered = g_mock_audio.active;
        g_mock_audio.music_available = true;
    } else if (source == MOS_AUDIO_SOURCE_MUSIC) {
        memset(&g_mock_audio.remembered, 0, sizeof(g_mock_audio.remembered));
        g_mock_audio.music_available = false;
    }
    /* An explicit single-track play replaces that source's owned queue. */
    {
        MockAudioQueue* q = MockAudioQueueFor(source);
        if (q != NULL) memset(q, 0, sizeof(*q));
    }
    MockAudioTrack next;
    memset(&next, 0, sizeof(next));
    next.source = source;
    next.state = MOS_AUDIO_PLAYBACK_PLAYING;
    next.route = g_mock_audio.active.route;
    next.volume = g_mock_audio.active.volume;
    snprintf(next.path, sizeof(next.path), "%s", path);
    snprintf(next.title, sizeof(next.title), "%s", effective);
    g_mock_audio.active = next;
    snprintf(g_mock_audio.track, sizeof(g_mock_audio.track), "%s", path);
    g_mock_audio.loop_on = (flags & MOS_AUDIO_LOOP) != 0;
    g_mock_audio.loop_start_ms = 0;
    g_mock_audio.obs_ready = false;
    if (source == MOS_AUDIO_SOURCE_VOICE) {
        /* Deterministic WAV parity: Voice opens the canonical 16 kHz mono
         * 16-bit WAV reader; a non-.wav name or ".bad" is observed ERROR. */
        const size_t len = strlen(path);
        const bool wav = len >= 4 && strcmp(path + len - 4, ".wav") == 0;
        g_mock_audio.obs_error = !wav || strstr(path, ".bad") != NULL ||
                                 strstr(path, "bad.wav") != NULL;
        snprintf(g_mock_audio.obs_error_text, sizeof(g_mock_audio.obs_error_text), "%s",
                 g_mock_audio.obs_error ? (wav ? "bad WAV header" : "unsupported WAV format")
                                        : "");
    } else {
        g_mock_audio.obs_error = strstr(path, ".bad") != NULL || strstr(path, "bad.mp3") != NULL;
        snprintf(g_mock_audio.obs_error_text, sizeof(g_mock_audio.obs_error_text), "%s",
                 g_mock_audio.obs_error ? "cannot open MP3" : "");
    }
    MockAudioBump();
    return MOS_OK;
}

static int32_t MockAudioDecoderAck(void) {
    if (g_mock_audio.active.source == MOS_AUDIO_SOURCE_NONE) return MOS_ERR_INVALID;
    g_mock_audio.obs_ready = true;
    g_mock_audio.obs_error = false;
    g_mock_audio.obs_error_text[0] = '\0';
    MockAudioBump();
    return MOS_OK;
}

static int32_t MockAudioDecoderFail(const char* text) {
    if (g_mock_audio.active.source == MOS_AUDIO_SOURCE_NONE) return MOS_ERR_INVALID;
    g_mock_audio.obs_ready = false;
    g_mock_audio.obs_error = true;
    snprintf(g_mock_audio.obs_error_text, sizeof(g_mock_audio.obs_error_text), "%s",
             text != NULL ? text : "");
    MockAudioBump();
    return MOS_OK;
}

static int32_t MockAudioPlay(void* host, const char* path, uint32_t flags) {
    (void)host;
    return MockAudioStart(path, NULL, MOS_AUDIO_SOURCE_MUSIC, flags);
}

static int32_t MockAudioPlaySession(void* host, const char* path, const char* title,
                                    uint32_t source, uint32_t flags) {
    (void)host;
    return MockAudioStart(path, title, source, flags);
}

static int32_t MockAudioPause(void* host) {
    (void)host;
    if (g_mock_audio.active.source == MOS_AUDIO_SOURCE_NONE ||
        g_mock_audio.active.state == MOS_AUDIO_PLAYBACK_IDLE) return MOS_ERR_INVALID;
    if (g_mock_audio.obs_error) return MOS_ERR_IO;
    if (g_mock_audio.active.state == MOS_AUDIO_PLAYBACK_PAUSED &&
        g_mock_audio.active.user_paused) return MOS_ERR_INVALID;
    g_mock_audio.active.user_paused = true;
    g_mock_audio.active.state = MOS_AUDIO_PLAYBACK_PAUSED;
    MockAudioBump();
    return MOS_OK;
}

static int32_t MockAudioResume(void* host) {
    (void)host;
    if (g_mock_audio.active.source == MOS_AUDIO_SOURCE_NONE ||
        g_mock_audio.active.state == MOS_AUDIO_PLAYBACK_IDLE) return MOS_ERR_INVALID;
    if (g_mock_audio.obs_error) return MOS_ERR_IO;
    if (g_mock_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (g_mock_audio.active.state == MOS_AUDIO_PLAYBACK_PLAYING &&
        !g_mock_audio.active.user_paused) return MOS_ERR_INVALID;
    g_mock_audio.active.user_paused = false;
    g_mock_audio.active.state = MOS_AUDIO_PLAYBACK_PLAYING;
    MockAudioBump();
    return MOS_OK;
}

static int32_t MockAudioStop(void* host) {
    (void)host;
    if (g_mock_audio.active.source != MOS_AUDIO_SOURCE_NONE) {
        const uint32_t route = g_mock_audio.active.route;
        const int32_t volume = g_mock_audio.active.volume;
        memset(&g_mock_audio.active, 0, sizeof(g_mock_audio.active));
        g_mock_audio.active.route = route;
        g_mock_audio.active.volume = volume;
        MockAudioBump();
    }
    return MOS_OK;
}

static int32_t MockAudioSeek(void* host, uint32_t position_ms) {
    (void)host;
    if (g_mock_audio.active.source == MOS_AUDIO_SOURCE_NONE ||
        g_mock_audio.active.state == MOS_AUDIO_PLAYBACK_IDLE) return MOS_ERR_INVALID;
    if (g_mock_audio.obs_error) return MOS_ERR_IO;
    if (g_mock_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (position_ms == UINT32_MAX) {
        /* Deterministic mock/simulator EOF convention: seeking to the end
         * completes the entry; an owned queue advances, the last ends it. */
        if (g_mock_audio.loop_on) {
            g_mock_audio.active.position_ms = 0;
            g_mock_audio.active.state = MOS_AUDIO_PLAYBACK_PLAYING;
            MockAudioBump();
            return MOS_OK;
        }
        MockAudioQueue* q = MockAudioQueueFor(g_mock_audio.active.source);
        if (q != NULL && q->count > 0 && q->index + 1 < q->count) {
            return MockAudioActivateEntry(g_mock_audio.active.source, q->index + 1)
                       ? MOS_OK
                       : MOS_ERR_INVALID;
        }
        g_mock_audio.active.state = MOS_AUDIO_PLAYBACK_IDLE;
        g_mock_audio.active.position_ms = g_mock_audio.active.duration_ms;
        g_mock_audio.obs_ready = true;
        MockAudioBump();
        return MOS_OK;
    }
    if (g_mock_audio.active.duration_ms != 0 &&
        position_ms > g_mock_audio.active.duration_ms) {
        position_ms = g_mock_audio.active.duration_ms;
    }
    g_mock_audio.active.position_ms = position_ms;
    MockAudioBump();
    return MOS_OK;
}

static int32_t MockAudioVolume(void* host, int32_t percent) {
    (void)host;
    if (percent < 0 || percent > 100) return MOS_ERR_INVALID;
    if (g_mock_audio.active.volume != percent) {
        g_mock_audio.active.volume = percent;
        MockAudioBump();
    }
    return MOS_OK;
}

static int32_t MockAudioRoute(void* host, uint32_t route) {
    (void)host;
    if (route != MOS_AUDIO_ROUTE_LOCAL && route != MOS_AUDIO_ROUTE_BT) {
        return MOS_ERR_INVALID;
    }
    if (g_mock_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (g_mock_audio.active.route != route) {
        g_mock_audio.active.route = route;
        MockAudioBump();
    }
    return MOS_OK;
}

static int32_t MockAudioInfo(void* host, mos_audio_info_t* out) {
    (void)host;
    if (out == NULL) return MOS_ERR_INVALID;
    memset(out, 0, sizeof(*out));
    if (g_mock_audio.active.source != MOS_AUDIO_SOURCE_NONE) {
        if (g_mock_audio.obs_error) {
            out->state = MOS_AUDIO_ERROR;
        } else if (!g_mock_audio.obs_ready) {
            out->state = MOS_AUDIO_IDLE; /* STARTING is never reported as PLAYING */
        } else if (g_mock_audio.active.state == MOS_AUDIO_PLAYBACK_PLAYING) {
            out->state = MOS_AUDIO_PLAYING;
        } else if (g_mock_audio.active.state == MOS_AUDIO_PLAYBACK_PAUSED) {
            out->state = MOS_AUDIO_PAUSED;
        } else {
            out->state = MOS_AUDIO_IDLE;
        }
    } else {
        out->state = MOS_AUDIO_IDLE;
    }
    out->position_ms = g_mock_audio.active.position_ms;
    out->duration_ms = g_mock_audio.active.duration_ms;
    out->route = g_mock_audio.active.route;
    out->volume = g_mock_audio.active.volume;
    out->track = g_mock_audio.track;
    return MOS_OK;
}

static mos_result_t MockAudioSessionInfo(void* host, mos_audio_session_t* out,
                                         uint32_t out_size) {
    (void)host;
    if (out == NULL || out_size < (uint32_t)sizeof(mos_audio_session_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_AUDIO_SESSION_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_audio_session_t) ||
        out->struct_size != out_size) return MOS_ERR_INVALID;
    mos_audio_session_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_AUDIO_SESSION_VERSION;
    const MockAudioTrack* t = &g_mock_audio.active;
    snap.revision = g_mock_audio.revision;
    snap.source = t->source;
    if (t->source == MOS_AUDIO_SOURCE_NONE) {
        snap.state = MOS_AUDIO_PLAYBACK_IDLE;
    } else if (g_mock_audio.obs_error) {
        snap.state = MOS_AUDIO_PLAYBACK_ERROR;
        snprintf(snap.error, sizeof(snap.error), "%s", g_mock_audio.obs_error_text);
    } else if (!g_mock_audio.obs_ready) {
        snap.state = MOS_AUDIO_PLAYBACK_STARTING;
    } else {
        snap.state = t->state;
    }
    snap.route = t->route;
    snap.volume = t->volume;
    snap.position_ms = t->position_ms;
    snap.duration_ms = t->duration_ms;
    snap.interruptions = g_mock_audio.interruptions;
    snap.next_request = g_mock_audio.next_request;
    snap.prev_request = g_mock_audio.prev_request;
    if (t->user_paused) snap.flags |= MOS_AUDIO_SESSION_FLAG_USER_PAUSED;
    if (g_mock_audio.music_available) snap.flags |= MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED;
    if (g_mock_audio.interruptions != 0) snap.flags |= MOS_AUDIO_SESSION_FLAG_INTERRUPTED;
    if (t->source != MOS_AUDIO_SOURCE_NONE && snap.state == MOS_AUDIO_PLAYBACK_IDLE &&
        t->state == MOS_AUDIO_PLAYBACK_IDLE) {
        snap.flags |= MOS_AUDIO_SESSION_FLAG_ENDED;
    }
    memcpy(snap.title, t->title, sizeof(snap.title));
    memcpy(snap.path, t->path, sizeof(snap.path));
    memcpy(out, &snap, sizeof(snap));
    return MOS_OK;
}

static mos_result_t MockAudioRestoreMusic(void* host) {
    (void)host;
    if (!g_mock_audio.music_available) return MOS_ERR_INVALID;
    if (g_mock_audio.interruptions != 0) return MOS_ERR_BUSY;
    const uint32_t route = g_mock_audio.active.route;
    const int32_t volume = g_mock_audio.active.volume;
    g_mock_audio.active = g_mock_audio.remembered;
    g_mock_audio.active.route = route;
    g_mock_audio.active.volume = volume;
    g_mock_audio.active.state = g_mock_audio.active.user_paused
                                    ? MOS_AUDIO_PLAYBACK_PAUSED
                                    : MOS_AUDIO_PLAYBACK_PLAYING;
    memset(&g_mock_audio.remembered, 0, sizeof(g_mock_audio.remembered));
    g_mock_audio.music_available = false;
    g_mock_audio.obs_ready = false;
    g_mock_audio.obs_error = false;
    g_mock_audio.obs_error_text[0] = '\0';
    MockAudioBump();
    return MOS_OK;
}

static int32_t MockAudioQueueSet(void* host, const mos_audio_queue_t* queue, uint32_t queue_size,
                                 uint32_t source, uint32_t flags) {
    (void)host;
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
    MockAudioQueue* q = MockAudioQueueFor(source);
    if (q == NULL) return MOS_ERR_UNSUPPORTED;
    if (g_mock_audio.interruptions != 0) return MOS_ERR_BUSY;
    MockAudioQueue next;
    memset(&next, 0, sizeof(next));
    next.count = queue->count;
    next.index = queue->count > 0 ? queue->start_index : 0;
    for (uint32_t i = 0; i < queue->count; ++i) {
        if (queue->paths[i][0] == '\0' ||
            !MockAudioTextOk(queue->paths[i], MOS_AUDIO_QUEUE_PATH_MAX)) {
            return MOS_ERR_INVALID;
        }
        char derived[MOS_AUDIO_QUEUE_TITLE_MAX + 1];
        const char* title = queue->titles[i];
        if (title[0] == '\0') {
            MockAudioTitleFromPath(queue->paths[i], derived, sizeof(derived));
            title = derived;
        }
        if (!MockAudioTextOk(title, MOS_AUDIO_QUEUE_TITLE_MAX)) return MOS_ERR_INVALID;
        snprintf(next.paths[i], sizeof(next.paths[i]), "%s", queue->paths[i]);
        snprintf(next.titles[i], sizeof(next.titles[i]), "%s", title);
    }
    *q = next;
    MockAudioBump();
    return MOS_OK;
}

static int32_t MockAudioQueueStart(void* host, uint32_t source, uint32_t index) {
    (void)host;
    if (source < (uint32_t)MOS_AUDIO_SOURCE_MUSIC ||
        source > (uint32_t)MOS_AUDIO_SOURCE_VOICE) {
        return MOS_ERR_INVALID;
    }
    if (source == (uint32_t)MOS_AUDIO_SOURCE_VOICE) return MOS_ERR_UNSUPPORTED;
    MockAudioQueue* q = MockAudioQueueFor(source);
    if (q == NULL || q->count == 0 || index >= q->count) return MOS_ERR_INVALID;
    if (g_mock_audio.interruptions != 0) return MOS_ERR_BUSY;
    return MockAudioActivateEntry(source, index) ? MOS_OK : MOS_ERR_INVALID;
}

static mos_result_t MockAudioQueueInfo(void* host, mos_audio_queue_info_t* out,
                                       uint32_t out_size) {
    (void)host;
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
    snap.source = g_mock_audio.active.source;
    MockAudioQueue* q = MockAudioQueueFor(g_mock_audio.active.source);
    if (q != NULL) {
        snap.count = q->count;
        snap.index = q->index;
    }
    *out = snap;
    return MOS_OK;
}

static mos_result_t MockAudioNextPrev(bool next) {
    MockAudioQueue* q = MockAudioQueueFor(g_mock_audio.active.source);
    if (q == NULL || q->count == 0) return MOS_ERR_UNSUPPORTED;
    if (g_mock_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (next ? (q->index + 1 >= q->count) : (q->index == 0)) return MOS_ERR_INVALID;
    const uint32_t target = next ? q->index + 1 : q->index - 1;
    if (!MockAudioActivateEntry(g_mock_audio.active.source, target)) return MOS_ERR_INVALID;
    if (next) ++g_mock_audio.next_request;
    else ++g_mock_audio.prev_request;
    return MOS_OK;
}

static mos_result_t MockAudioNext(void* host) {
    (void)host;
    return MockAudioNextPrev(true);
}

static mos_result_t MockAudioPrev(void* host) {
    (void)host;
    return MockAudioNextPrev(false);
}

static int32_t MockMicStart(void* host, const char* path, uint32_t flags) {
    (void)host;
    if (path == NULL || path[0] == '\0' || flags != 0 || strlen(path) > MOS_MICROPHONE_PATH_MAX) {
        return MOS_ERR_INVALID;
    }
    if (strstr(path, "nosd") != NULL || strstr(path, "full") != NULL) return MOS_ERR_IO;
    if (strstr(path, "denied") != NULL) return MOS_ERR_DENIED;
    if (strstr(path, "busy") != NULL) return MOS_ERR_BUSY;
    if (g_mock_mic.active) return MOS_ERR_BUSY;
    memset(&g_mock_mic, 0, sizeof(g_mock_mic));
    snprintf(g_mock_mic.path, sizeof(g_mock_mic.path), "%s", path);
    g_mock_mic.state = MOS_MICROPHONE_RECORDING;
    g_mock_mic.active = true;
    return MOS_OK;
}

static int32_t MockMicInfo(void* host, mos_microphone_info_t* out, uint32_t out_size) {
    (void)host;
    if (out == NULL || out_size < (uint32_t)sizeof(mos_microphone_info_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_MICROPHONE_INFO_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_microphone_info_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    if (g_mock_mic.active && g_mock_mic.state == MOS_MICROPHONE_RECORDING) {
        if (g_mock_mic.elapsed_ms < MOS_MICROPHONE_MAX_MS) {
            g_mock_mic.elapsed_ms += 40;
            if (g_mock_mic.elapsed_ms > MOS_MICROPHONE_MAX_MS) {
                g_mock_mic.elapsed_ms = MOS_MICROPHONE_MAX_MS;
            }
        }
        g_mock_mic.level = 1200u + (g_mock_mic.elapsed_ms % 4000u);
        if (strstr(g_mock_mic.path, ".err") != NULL && g_mock_mic.elapsed_ms >= 80) {
            g_mock_mic.active = false;
            g_mock_mic.state = MOS_MICROPHONE_ERROR;
            g_mock_mic.level = 0;
            snprintf(g_mock_mic.error, sizeof(g_mock_mic.error), "%s", "storage write failed");
        } else if (g_mock_mic.elapsed_ms >= MOS_MICROPHONE_MAX_MS) {
            g_mock_mic.active = false;
            g_mock_mic.state = MOS_MICROPHONE_FINISHED;
            g_mock_mic.level = 0;
        }
    }
    mos_microphone_info_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_MICROPHONE_INFO_VERSION;
    snap.state = (uint32_t)g_mock_mic.state;
    snap.flags = g_mock_mic.flags;
    snap.elapsed_ms = g_mock_mic.elapsed_ms;
    snap.max_ms = MOS_MICROPHONE_MAX_MS;
    snap.level = g_mock_mic.state == MOS_MICROPHONE_RECORDING ? g_mock_mic.level : 0;
    snprintf(snap.path, sizeof(snap.path), "%s", g_mock_mic.path);
    if (g_mock_mic.state == MOS_MICROPHONE_ERROR) {
        snprintf(snap.error, sizeof(snap.error), "%s", g_mock_mic.error);
    }
    memcpy(out, &snap, sizeof(snap));
    return MOS_OK;
}

static int32_t MockMicPause(void* host, bool paused) {
    (void)host;
    if (!g_mock_mic.active) return MOS_ERR_INVALID;
    g_mock_mic.state = paused ? MOS_MICROPHONE_PAUSED : MOS_MICROPHONE_RECORDING;
    return MOS_OK;
}

static int32_t MockMicStop(void* host) {
    (void)host;
    if (g_mock_mic.active) {
        g_mock_mic.active = false;
        g_mock_mic.state = MOS_MICROPHONE_FINISHED;
        g_mock_mic.level = 0;
        g_mock_mic.error[0] = '\0';
    }
    return MOS_OK; /* idempotent */
}

static struct mos_api* MockInit(int32_t width, int32_t height, mos_caps_t caps,
                                const char* language) {
    MockReset(width, height, caps, language);
    g_mock_api.root = MockRoot;
    g_mock_api.label = MockLabel;
    g_mock_api.button = MockButtonNew;
    g_mock_api.text_area = MockTextArea;
    g_mock_api.list = MockList;
    g_mock_api.list_row_add = MockListRowAdd;
    g_mock_api.image = MockImage;
    g_mock_api.canvas = MockCanvas;
    g_mock_api.set_text = MockSetTextFn;
    g_mock_api.get_text = MockGetText;
    g_mock_api.set_style = MockSetStyle;
    g_mock_api.set_enabled = MockSetEnabled;
    g_mock_api.set_visible = MockSetVisible;
    g_mock_api.set_rect = MockSetRect;
    g_mock_api.clear = MockClear;
    g_mock_api.destroy = MockDestroy;
    g_mock_api.invalidate = MockInvalidate;
    g_mock_api.get_cursor = MockGetCursor;
    g_mock_api.set_cursor = MockSetCursor;
    g_mock_api.insert_text = MockInsertText;
    g_mock_api.replace_text = MockReplaceText;
    g_mock_api.focus = MockFocus;
    g_mock_api.show_keyboard = MockShowKeyboard;
    g_mock_api.dialog_message = MockDialogMessage;
    g_mock_api.dialog_confirm = MockDialogConfirm;
    g_mock_api.toast = MockToast;
    g_mock_api.font_load = MockFontLoad;
    g_mock_api.font_free = MockFontFree;
    g_mock_api.text_measure = MockTextMeasure;
    g_mock_api.text_wrap = MockTextWrap;
    g_mock_api.canvas_clear = MockCanvasClear;
    g_mock_api.canvas_pixel = MockCanvasPixel;
    g_mock_api.canvas_line = MockCanvasLine;
    g_mock_api.canvas_rect = MockCanvasRect;
    g_mock_api.canvas_text = MockCanvasText;
    g_mock_api.canvas_blit = MockCanvasBlit;
    g_mock_api.canvas_commit = MockCanvasCommit;
    g_mock_api.file_open = MockFileOpen;
    g_mock_api.file_read = MockFileRead;
    g_mock_api.file_write = MockFileWrite;
    g_mock_api.file_seek = MockFileSeek;
    g_mock_api.file_size = MockFileSize;
    g_mock_api.file_close = MockFileClose;
    g_mock_api.file_truncate = MockFileTruncate;
    g_mock_api.file_remove = MockFileRemove;
    g_mock_api.file_rename = MockFileRename;
    g_mock_api.dir_list = MockDirList;
    g_mock_api.shared_read = MockSharedRead;
    g_mock_api.time_epoch = MockTimeEpoch;
    g_mock_api.battery_percent = MockBattery;
    g_mock_api.notify = MockNotify;
    g_mock_api.vibrate = MockVibrate;
    g_mock_api.keep_awake = MockKeepAwake;
    g_mock_api.exit = MockExit;
    g_mock_api.setting_get = MockSettingGet;
    g_mock_api.setting_set = MockSettingSet;
    g_mock_api.task_spawn = MockTaskSpawn;
    g_mock_api.task_join = MockTaskJoin;
    g_mock_api.mutex_create = MockMutexCreate;
    g_mock_api.mutex_lock = MockMutexLock;
    g_mock_api.mutex_unlock = MockMutexUnlock;
    g_mock_api.sleep_ms = MockSleep;
    g_mock_api.http_request = MockHttp;
    g_mock_api.display_refresh = MockDisplayRefresh;
    g_mock_api.dir_create = MockDirCreate;
    g_mock_api.shared_read_at = MockSharedReadAt;
    g_mock_api.secret_set = MockSecretSet;
    g_mock_api.secret_get = MockSecretGet;
    g_mock_api.secret_remove = MockSecretRemove;
    g_mock_api.font_count = MockFontCount;
    g_mock_api.font_name = MockFontName;
    g_mock_api.font_available = MockFontAvailable;
    g_mock_api.http_request_ex = MockHttpEx;
    g_mock_api.reading_context_get = MockReadingContextGet;
    g_mock_api.intent_submit = MockIntentSubmit;
    g_mock_api.intent_status = MockIntentStatus;
    g_mock_api.intent_take = MockIntentTake;
    g_mock_api.intent_finish = MockIntentFinish;
    g_mock_api.audio_play = MockAudioPlay;
    g_mock_api.audio_pause = MockAudioPause;
    g_mock_api.audio_resume = MockAudioResume;
    g_mock_api.audio_stop = MockAudioStop;
    g_mock_api.audio_seek_ms = MockAudioSeek;
    g_mock_api.audio_volume = MockAudioVolume;
    g_mock_api.audio_route = MockAudioRoute;
    g_mock_api.audio_info = MockAudioInfo;
    g_mock_api.audio_play_session = MockAudioPlaySession;
    g_mock_api.audio_session_info = MockAudioSessionInfo;
    g_mock_api.audio_restore_music = MockAudioRestoreMusic;
    g_mock_api.audio_next = MockAudioNext;
    g_mock_api.audio_prev = MockAudioPrev;
    g_mock_api.audio_queue_set = MockAudioQueueSet;
    g_mock_api.audio_queue_start = MockAudioQueueStart;
    g_mock_api.audio_queue_info = MockAudioQueueInfo;
    g_mock_api.local_time_snapshot = MockLocalTimeSnapshot;
    g_mock_api.audio_mic_start = MockMicStart;
    g_mock_api.audio_mic_info = MockMicInfo;
    g_mock_api.audio_mic_pause = MockMicPause;
    g_mock_api.audio_mic_stop = MockMicStop;
    return &g_mock_api;
}

/* Every non-zero-sized widget must stay inside the drawable area. */
static void MockCheckBounds(int32_t width, int32_t height, const char* label) {
    bool ok = true;
    for (int32_t i = 0; i < g_mock_widget_count; ++i) {
        MockWidget* w = &g_mock_widgets[i];
        if (w->rect.w <= 0 || w->rect.h <= 0) {
            printf("  widget %d (%s \"%.20s\") has empty size\n", i, w->kind, w->text);
            ok = false;
        }
        if (w->rect.x < 0 || w->rect.y < 0 || w->rect.x + w->rect.w > width ||
            w->rect.y + w->rect.h > height) {
            printf("  widget %d (%s \"%.20s\") escapes %dx%d: %d,%d %dx%d\n", i, w->kind,
                   w->text, width, height, w->rect.x, w->rect.y, w->rect.w, w->rect.h);
            ok = false;
        }
    }
    MockCheck(ok, label);
}
