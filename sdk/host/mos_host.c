/*
 * Host harness for Mos apps: runs an app against a stubbed API on a PC.
 *
 *   cc -I sdk/include sdk/host/mos_host.c sdk/samples/hello/hello.c -o mos_host
 *   ./mos_host
 *
 * It prints every host call the app makes and can "tap" the first button so
 * callback paths are exercised. This is the seed of the real simulator.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mos_api.h"

/* P1-09 portable SDK-only civil/snapshot math helper. */
#include "mos_time_math.h"

typedef struct {
    char kind[16];
    char text[64];
    mos_event_cb cb;
    void* context;
    mos_rect_t rect;
    int id;
} MockWidget;

static MockWidget g_widgets[64];
static int g_widget_count;
static mos_event_cb g_last_button_cb;
static void* g_last_button_ctx;

static MockWidget g_root = {"root", "", NULL, NULL, {0, 0, 0, 0}, 0};

static void* MockRoot(void* host) {
    (void)host;
    return (void*)&g_root;
}

static MockWidget* NewWidget(const char* kind, mos_rect_t rect, const char* text, mos_event_cb cb, void* ctx) {
    if (g_widget_count >= 64) {
        return NULL;
    }
    MockWidget* w = &g_widgets[g_widget_count];
    memset(w, 0, sizeof(*w));
    snprintf(w->kind, sizeof(w->kind), "%s", kind);
    if (text) {
        snprintf(w->text, sizeof(w->text), "%s", text);
    }
    w->rect = rect;
    w->cb = cb;
    w->context = ctx;
    w->id = g_widget_count;
    printf("  + %-9s id=%d rect=%d,%d %dx%d text=\"%s\"\n", kind, w->id, rect.x, rect.y, rect.w, rect.h,
           w->text);
    ++g_widget_count;
    return w;
}

static void* MockLabel(void* h, void* parent, mos_rect_t r, const char* text) {
    (void)h; (void)parent;
    return NewWidget("label", r, text, NULL, NULL);
}

static void* MockButton(void* h, void* parent, mos_rect_t r, const char* text, mos_event_cb cb, void* ctx) {
    (void)h; (void)parent;
    MockWidget* w = NewWidget("button", r, text, cb, ctx);
    g_last_button_cb = cb;
    g_last_button_ctx = ctx;
    return w;
}

static void* MockTextArea(void* h, void* parent, mos_rect_t r, const char* text, uint32_t max, mos_event_cb cb,
                          void* ctx) {
    (void)h; (void)parent; (void)max;
    return NewWidget("text_area", r, text, cb, ctx);
}

static void* MockList(void* h, void* parent, mos_rect_t r, mos_event_cb cb, void* ctx) {
    (void)h; (void)parent;
    return NewWidget("list", r, "", cb, ctx);
}

static int32_t MockListRow(void* h, void* list, const char* text) {
    (void)h; (void)list;
    printf("  + list_row \"%s\"\n", text);
    return 0;
}

static void* MockImage(void* h, void* parent, mos_rect_t r, const mos_bitmap_t* bmp) {
    (void)h; (void)parent; (void)bmp;
    return NewWidget("image", r, "", NULL, NULL);
}

static void* MockCanvas(void* h, void* parent, mos_rect_t r, mos_event_cb cb, void* ctx) {
    (void)h; (void)parent;
    return NewWidget("canvas", r, "", cb, ctx);
}

static void MockSetText(void* h, void* widget, const char* text) {
    (void)h;
    MockWidget* w = (MockWidget*)widget;
    if (w) {
        snprintf(w->text, sizeof(w->text), "%s", text ? text : "");
        printf("  set_text id=%d \"%s\"\n", w->id, w->text);
    }
}

static const char* MockGetText(void* h, void* widget) {
    (void)h;
    MockWidget* w = (MockWidget*)widget;
    return w ? w->text : "";
}

static void MockSetStyle(void* h, void* widget, const mos_style_t* s) {
    (void)h; (void)widget;
    printf("  set_style size=%d align=%d radius=%d border=%d filled=%d\n", s->font_size, s->align, s->radius,
           s->border, s->filled);
}

static void MockSetEnabled(void* h, void* w, bool e) { (void)h; (void)w; (void)e; }
static void MockSetVisible(void* h, void* w, bool v) { (void)h; (void)w; (void)v; }
static void MockSetRect(void* h, void* w, mos_rect_t r) { (void)h; (void)w; (void)r; }

static void MockClear(void* h, void* widget) { (void)h; printf("  clear id=%d\n", ((MockWidget*)widget)->id); }
static void MockDestroy(void* h, void* widget) { (void)h; printf("  destroy id=%d\n", ((MockWidget*)widget)->id); }
static void MockInvalidate(void* h, void* w) { (void)h; (void)w; }

static int32_t MockGetCursor(void* h, void* w) { (void)h; (void)w; return 0; }
static void MockSetCursor(void* h, void* w, int32_t o) { (void)h; (void)w; (void)o; }
static void MockInsertText(void* h, void* w, int32_t o, const char* t) { (void)h; (void)w; (void)o; (void)t; }
static void MockReplaceText(void* h, void* w, int32_t a, int32_t b, const char* t) {
    (void)h; (void)w; (void)a; (void)b; (void)t;
}
static void MockFocus(void* h, void* w) { (void)h; (void)w; }
static void MockShowKeyboard(void* h, void* w, bool s) { (void)h; (void)w; (void)s; }
static void MockDialogMessage(void* h, const char* t, const char* x, mos_event_cb cb, void* c) {
    (void)h; (void)t; (void)x; (void)cb; (void)c;
}
static void MockDialogConfirm(void* h, const char* t, const char* x, mos_event_cb cb, void* c) {
    (void)h; (void)t; (void)x; (void)cb; (void)c;
}
static void MockToast(void* h, const char* text) { (void)h; printf("  toast \"%s\"\n", text); }

static const void* MockFontLoad(void* h, const char* name, int32_t size) {
    (void)h; (void)name; (void)size;
    return (const void*)0x1;
}
static void MockFontFree(void* h, const void* f) { (void)h; (void)f; }
static void MockTextMeasure(void* h, const void* f, const char* text, int32_t max_w, int32_t* w, int32_t* h2) {
    (void)h; (void)f;
    if (w) *w = (int32_t)(strlen(text) * 8);   /* crude but deterministic */
    if (h2) *h2 = 20;
    if (max_w > 0 && w && *w > max_w) *w = max_w;
}
static int32_t MockTextWrap(void* h, const void* f, const char* text, int32_t width, int32_t* off, int32_t max) {
    (void)h; (void)f; (void)text; (void)width; (void)off;
    return max > 0 ? 1 : 0;
}

static void MockCanvasPixel(void* h, void* c, int32_t a, int32_t b, uint8_t l) { (void)h; (void)c; (void)a; (void)b; (void)l; }
static void MockCanvasClear(void* h, void* c, uint8_t level) { (void)h; (void)c; (void)level; }
static void MockCanvasLine(void* h, void* c, int32_t a, int32_t b, int32_t d, int32_t e, uint8_t l) {
    (void)h; (void)c; (void)a; (void)b; (void)d; (void)e; (void)l;
}
static void MockCanvasRect(void* h, void* c, mos_rect_t r, uint8_t l, int32_t t, bool f) {
    (void)h; (void)c; (void)r; (void)l; (void)t; (void)f;
}
static void MockCanvasText(void* h, void* c, const void* f, int32_t x, int32_t y, const char* t, uint8_t l) {
    (void)h; (void)c; (void)f; (void)x; (void)y; (void)t; (void)l;
}
static void MockCanvasBlit(void* h, void* c, const mos_bitmap_t* b, int32_t x, int32_t y, uint8_t t) {
    (void)h; (void)c; (void)b; (void)x; (void)y; (void)t;
}
static void MockCanvasCommit(void* h, void* c) { (void)h; (void)c; printf("  canvas_commit\n"); }

static void* MockFileOpen(void* h, const char* p, uint32_t f) { (void)h; (void)p; (void)f; return NULL; }
static int32_t MockFileRead(void* h, void* f, void* b, uint32_t n) { (void)h; (void)f; (void)b; (void)n; return -1; }
static int32_t MockFileWrite(void* h, void* f, const void* b, uint32_t n) { (void)h; (void)f; (void)b; (void)n; return -1; }
static int32_t MockFileSeek(void* h, void* f, int64_t o, int w) { (void)h; (void)f; (void)o; (void)w; return -1; }
static int64_t MockFileSize(void* h, void* f) { (void)h; (void)f; return 0; }
static void MockFileClose(void* h, void* f) { (void)h; (void)f; }
static mos_result_t MockFileTruncate(void* h, const char* p, int64_t s) { (void)h; (void)p; (void)s; return MOS_OK; }
static mos_result_t MockFileRemove(void* h, const char* p) { (void)h; (void)p; return MOS_OK; }
static mos_result_t MockFileRename(void* h, const char* a, const char* b) { (void)h; (void)a; (void)b; return MOS_OK; }
static int32_t MockDirList(void* h, const char* p, void* o, uint32_t n) { (void)h; (void)p; (void)o; (void)n; return 0; }
static mos_result_t MockSharedRead(void* h, const char* p, void* b, uint32_t n, uint32_t* r) {
    (void)h; (void)p; (void)b; (void)n;
    if (r) *r = 0;
    return MOS_OK;
}

static int64_t MockTime(void* h) { (void)h; return 1765000000; }
static int32_t g_host_tz_offset_min;

static mos_result_t MockLocalTimeSnapshot(void* h, mos_local_time_snapshot_t* out,
                                          uint32_t out_size) {
    (void)h;
    printf("  local_time_snapshot\n");
    return mos_time_math_build_snapshot(MockTime(NULL), g_host_tz_offset_min, out, out_size);
}
static int32_t MockBattery(void* h) { (void)h; return 95; }
static void MockNotify(void* h, const char* t, const char* x) { (void)h; printf("  notify \"%s\" / \"%s\"\n", t, x); }
static void MockVibrate(void* h, uint32_t ms) { (void)h; (void)ms; }
static void MockKeepAwake(void* h, bool on) { (void)h; (void)on; }
static void MockExit(void* h, int32_t code) { (void)h; printf("  exit(%d)\n", (int)code); }
static bool MockSettingGet(void* h, const char* k, char* out, uint32_t n) {
    (void)h;
    if (k == NULL || out == NULL || n == 0 || strcmp(k, "locale.tz_offset_min") != 0) {
        return false;
    }
    snprintf(out, n, "%d", (int)g_host_tz_offset_min);
    return true;
}
static bool MockSettingSet(void* h, const char* k, const char* v) {
    (void)h;
    if (k == NULL || v == NULL) return false;
    if (strcmp(k, "locale.tz_offset_min") == 0) {
        g_host_tz_offset_min = mos_time_math_parse_offset(v);
    }
    return true;
}

static void* MockTaskSpawn(void* h, void (*fn)(void*), void* a, const char* n, uint32_t s, int32_t p) {
    (void)h; (void)fn; (void)a; (void)n; (void)s; (void)p;
    return NULL;
}
static void MockTaskJoin(void* h, void* t) { (void)h; (void)t; }
static void* MockMutexCreate(void* h) { (void)h; return NULL; }
static bool MockMutexLock(void* h, void* m, uint32_t t) { (void)h; (void)m; (void)t; return true; }
static void MockMutexUnlock(void* h, void* m) { (void)h; (void)m; }
static void MockSleep(void* h, uint32_t ms) { (void)h; (void)ms; }

static int32_t MockHttp(void* h, const char* method, const char* url, const char* headers, const uint8_t* body,
                        uint32_t len, void (*cb)(void*, const uint8_t*, uint32_t), void* ctx) {
    (void)h; (void)method; (void)url; (void)headers; (void)body; (void)len; (void)cb; (void)ctx;
    return 0;
}

/* ---------------------------------------------------- ABI 2.1 stubs */

static void MockDisplayRefresh(void* h, uint32_t mode) {
    (void)h;
    printf("  display_refresh(%u)\n", (unsigned)mode);
}

static int32_t MockDirCreate(void* h, const char* path) {
    (void)h;
    printf("  dir_create \"%s\"\n", path != NULL ? path : "");
    return MOS_OK;
}

static int32_t MockSharedReadAt(void* h, const char* path, int64_t offset, void* buffer, uint32_t bytes,
                                uint32_t* read) {
    (void)h;
    printf("  shared_read_at \"%s\" @%lld (%u B)\n", path != NULL ? path : "", (long long)offset, (unsigned)bytes);
    if (buffer != NULL && bytes > 0) {
        ((char*)buffer)[0] = 'x';
    }
    if (read != NULL) {
        *read = buffer != NULL && bytes > 0 ? 1u : 0u;
    }
    return MOS_OK;
}

static char g_secret_key[32];
static char g_secret_value[64];

static bool MockSecretSet(void* h, const char* key, const char* value) {
    (void)h;
    printf("  secret_set \"%s\"\n", key != NULL ? key : "");
    if (key == NULL || value == NULL) {
        return false;
    }
    snprintf(g_secret_key, sizeof(g_secret_key), "%s", key);
    snprintf(g_secret_value, sizeof(g_secret_value), "%s", value);
    return true;
}

static bool MockSecretGet(void* h, const char* key, char* out, uint32_t max_bytes) {
    (void)h;
    if (key == NULL || out == NULL || max_bytes == 0 || strcmp(key, g_secret_key) != 0) {
        return false;
    }
    snprintf(out, max_bytes, "%s", g_secret_value);
    return true;
}

static bool MockSecretRemove(void* h, const char* key) {
    (void)h;
    if (key != NULL && strcmp(key, g_secret_key) == 0) {
        g_secret_key[0] = '\0';
        g_secret_value[0] = '\0';
    }
    return true;
}

static int32_t MockFontCount(void* h) { (void)h; return 1; }
static const char* MockFontName(void* h, int32_t index) { (void)h; return index == 0 ? "Montserrat" : NULL; }
static bool MockFontAvailable(void* h, const char* name) {
    (void)h;
    return name != NULL && strcmp(name, "Montserrat") == 0;
}

static int32_t MockHttpEx(void* h, const char* method, const char* url, const char* headers, const uint8_t* body,
                          uint32_t len, uint32_t timeout, int32_t* status,
                          void (*cb)(void*, const uint8_t*, uint32_t), void* ctx) {
    (void)h; (void)method; (void)url; (void)headers; (void)body; (void)len; (void)timeout; (void)cb; (void)ctx;
    if (status != NULL) {
        *status = 0;
    }
    return MOS_ERR_UNSUPPORTED;
}

static mos_result_t MockReadingContextGet(void* h, mos_reading_context_t* out, uint32_t out_size) {
    (void)h;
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
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_READING_CONTEXT_VERSION;
    return MOS_OK;
}

static mos_intent_t g_intent_payload;
static uint32_t g_intent_id;
static uint32_t g_intent_action;
static uint32_t g_intent_next_id;
static uint32_t g_intent_state;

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

static mos_result_t MockIntentSubmit(void* h, const mos_intent_t* intent, uint32_t intent_size,
                                     uint32_t* request_id_out) {
    (void)h;
    if (request_id_out == NULL || intent == NULL ||
        intent_size < (uint32_t)sizeof(mos_intent_t) ||
        intent->struct_size != (uint32_t)sizeof(mos_intent_t) ||
        intent_size != (uint32_t)sizeof(mos_intent_t)) {
        return MOS_ERR_INVALID;
    }
    if (g_intent_state == MOS_INTENT_STATE_PENDING) return MOS_ERR_BUSY;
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
    ++g_intent_next_id;
    if (g_intent_next_id == 0) g_intent_next_id = 1;
    g_intent_id = g_intent_next_id;
    g_intent_action = intent->action;
    g_intent_payload = *intent;
    g_intent_payload.struct_size = (uint32_t)sizeof(mos_intent_t);
    g_intent_payload.version = MOS_INTENT_VERSION;
    g_intent_state = MOS_INTENT_STATE_PENDING;
    *request_id_out = g_intent_id;
    return MOS_OK;
}

static mos_result_t MockIntentStatus(void* h, mos_intent_result_t* out, uint32_t out_size) {
    (void)h;
    if (out == NULL || out_size < (uint32_t)sizeof(mos_intent_result_t)) return MOS_ERR_INVALID;
    if (out->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_intent_result_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_INTENT_VERSION;
    if (g_intent_state == MOS_INTENT_STATE_PENDING) {
        out->request_id = g_intent_id;
        out->action = g_intent_action;
        out->state = MOS_INTENT_STATE_PENDING;
        out->outcome = MOS_INTENT_OUTCOME_NONE;
        snprintf(out->detail, sizeof(out->detail), "pending");
    } else {
        out->state = MOS_INTENT_STATE_IDLE;
        out->outcome = MOS_INTENT_OUTCOME_NONE;
        snprintf(out->detail, sizeof(out->detail), "idle");
    }
    return MOS_OK;
}

static mos_result_t MockIntentTake(void* h, uint32_t request_id, mos_intent_t* out,
                                   uint32_t out_size) {
    (void)h;
    if (out == NULL || out_size < (uint32_t)sizeof(mos_intent_t)) return MOS_ERR_INVALID;
    if (out->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_intent_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    if (g_intent_state != MOS_INTENT_STATE_PENDING || request_id != g_intent_id)
        return MOS_ERR_INVALID;
    (void)g_intent_payload;
    return MOS_ERR_DENIED;
}

static mos_result_t MockIntentFinish(void* h, uint32_t request_id, uint32_t outcome) {
    (void)h;
    if (outcome == MOS_INTENT_OUTCOME_NONE || outcome > MOS_INTENT_OUTCOME_FAILED)
        return MOS_ERR_INVALID;
    if (g_intent_state != MOS_INTENT_STATE_PENDING || request_id != g_intent_id)
        return MOS_ERR_INVALID;
    return MOS_ERR_DENIED;
}

/* ---------------------------------------------------- audio + session */
typedef struct {
    uint32_t source, state, route;
    int32_t volume;
    uint32_t position_ms, duration_ms;
    bool user_paused;
    char path[MOS_AUDIO_SESSION_PATH_MAX + 1];
    char title[MOS_AUDIO_SESSION_TITLE_MAX + 1];
} HostAudioTrack;

typedef struct {
    uint32_t count, index;
    char paths[MOS_AUDIO_QUEUE_MAX_ENTRIES][MOS_AUDIO_QUEUE_PATH_MAX + 1];
    char titles[MOS_AUDIO_QUEUE_MAX_ENTRIES][MOS_AUDIO_QUEUE_TITLE_MAX + 1];
} HostAudioQueue;

typedef struct {
    HostAudioTrack active, remembered;
    HostAudioQueue music_queue, book_queue;
    bool music_available;
    uint32_t interruptions, next_request, prev_request, revision;
    bool loop_on;
    uint32_t loop_start_ms;
    bool obs_ready;
    bool obs_error;
    char obs_error_text[MOS_AUDIO_SESSION_ERROR_MAX + 1];
    char track[MOS_AUDIO_SESSION_PATH_MAX + 1];
} HostAudioState;

static HostAudioState g_audio;

static void HostAudioReset(void) {
    memset(&g_audio, 0, sizeof(g_audio));
    g_audio.active.route = MOS_AUDIO_ROUTE_LOCAL;
    g_audio.active.volume = 70;
    g_audio.revision = 1;
}

static void HostAudioBump(void) {
    if (++g_audio.revision == 0) ++g_audio.revision;
}

static bool HostTextFits(const char* text, size_t max_content) {
    if (text == NULL) return false;
    size_t n = 0;
    while (text[n] != '\0') {
        if (++n > max_content) return false;
    }
    return true;
}

static HostAudioQueue* HostAudioQueueFor(uint32_t source) {
    if (source == MOS_AUDIO_SOURCE_MUSIC) return &g_audio.music_queue;
    if (source == MOS_AUDIO_SOURCE_BOOK) return &g_audio.book_queue;
    return NULL;
}

/* Activate owned queue entry `index` with the same remembered-Music and
 * observed-error rules as a direct start. Does not bump next/prev counters. */
static bool HostAudioActivateEntry(uint32_t source, uint32_t index) {
    HostAudioQueue* q = HostAudioQueueFor(source);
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
    HostAudioTrack next;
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
    HostAudioBump();
    printf("  audio_queue          source=%u index=%u -> \"%s\" (%s)\n", (unsigned)source,
           (unsigned)index, title, path);
    return true;
}

static int32_t HostAudioStart(const char* path, const char* title, uint32_t source,
                              uint32_t flags) {
    if (path == NULL || path[0] == '\0' ||
        source < (uint32_t)MOS_AUDIO_SOURCE_MUSIC ||
        source > (uint32_t)MOS_AUDIO_SOURCE_VOICE ||
        (flags & ~(uint32_t)MOS_AUDIO_LOOP) != 0 ||
        !HostTextFits(path, MOS_AUDIO_SESSION_PATH_MAX)) return MOS_ERR_INVALID;
    char derived[MOS_AUDIO_SESSION_TITLE_MAX + 1];
    const char* base = path;
    const char* slash = strrchr(base, '/');
    if (slash != NULL) base = slash + 1;
    size_t dn = 0;
    while (base[dn] != '\0' && dn + 1 < sizeof(derived)) ++dn;
    memcpy(derived, base, dn);
    derived[dn] = '\0';
    const char* eff = (title != NULL && title[0] != '\0') ? title : derived;
    if (!HostTextFits(eff, MOS_AUDIO_SESSION_TITLE_MAX)) return MOS_ERR_INVALID;
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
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
        HostAudioQueue* q = HostAudioQueueFor(source);
        if (q != NULL) memset(q, 0, sizeof(*q));
    }
    HostAudioTrack next;
    memset(&next, 0, sizeof(next));
    next.source = source;
    next.state = MOS_AUDIO_PLAYBACK_PLAYING;
    next.route = g_audio.active.route;
    next.volume = g_audio.active.volume;
    snprintf(next.path, sizeof(next.path), "%s", path);
    snprintf(next.title, sizeof(next.title), "%s", eff);
    g_audio.active = next;
    snprintf(g_audio.track, sizeof(g_audio.track), "%s", path);
    g_audio.loop_on = (flags & MOS_AUDIO_LOOP) != 0;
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
    HostAudioBump();
    printf("  audio_play_session path=\"%s\" title=\"%s\" source=%u loop=%d\n",
           path, eff, (unsigned)source, (int)g_audio.loop_on);
    return MOS_OK;
}

static int32_t MockAudioPlay(void* h, const char* path, uint32_t flags) {
    (void)h;
    return HostAudioStart(path, NULL, MOS_AUDIO_SOURCE_MUSIC, flags);
}

static int32_t MockAudioPlaySession(void* h, const char* path, const char* title,
                                    uint32_t source, uint32_t flags) {
    (void)h;
    return HostAudioStart(path, title, source, flags);
}

static int32_t MockAudioPause(void* h) {
    (void)h;
    printf("  audio_pause\n");
    if (g_audio.active.source == MOS_AUDIO_SOURCE_NONE ||
        g_audio.active.state == MOS_AUDIO_PLAYBACK_IDLE) return MOS_ERR_INVALID;
    if (g_audio.obs_error) return MOS_ERR_IO;
    if (g_audio.active.state == MOS_AUDIO_PLAYBACK_PAUSED &&
        g_audio.active.user_paused) return MOS_ERR_INVALID;
    g_audio.active.user_paused = true;
    g_audio.active.state = MOS_AUDIO_PLAYBACK_PAUSED;
    HostAudioBump();
    return MOS_OK;
}

static int32_t MockAudioResume(void* h) {
    (void)h;
    printf("  audio_resume\n");
    if (g_audio.active.source == MOS_AUDIO_SOURCE_NONE ||
        g_audio.active.state == MOS_AUDIO_PLAYBACK_IDLE) return MOS_ERR_INVALID;
    if (g_audio.obs_error) return MOS_ERR_IO;
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (g_audio.active.state == MOS_AUDIO_PLAYBACK_PLAYING) return MOS_ERR_INVALID;
    g_audio.active.user_paused = false;
    g_audio.active.state = MOS_AUDIO_PLAYBACK_PLAYING;
    HostAudioBump();
    return MOS_OK;
}

static int32_t MockAudioStop(void* h) {
    (void)h;
    printf("  audio_stop\n");
    if (g_audio.active.source != MOS_AUDIO_SOURCE_NONE) {
        const uint32_t route = g_audio.active.route;
        const int32_t volume = g_audio.active.volume;
        memset(&g_audio.active, 0, sizeof(g_audio.active));
        g_audio.active.route = route;
        g_audio.active.volume = volume;
        HostAudioBump();
    }
    return MOS_OK;
}

static int32_t MockAudioSeek(void* h, uint32_t position_ms) {
    (void)h;
    printf("  audio_seek_ms %u\n", (unsigned)position_ms);
    if (g_audio.active.source == MOS_AUDIO_SOURCE_NONE ||
        g_audio.active.state == MOS_AUDIO_PLAYBACK_IDLE) return MOS_ERR_INVALID;
    if (g_audio.obs_error) return MOS_ERR_IO;
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (position_ms == UINT32_MAX) {
        /* Deterministic logger/simulator EOF convention: seeking to the end
         * completes the entry. An owned queue advances; the last ends it. */
        if (g_audio.loop_on) {
            g_audio.active.position_ms = 0;
            g_audio.active.state = MOS_AUDIO_PLAYBACK_PLAYING;
            HostAudioBump();
            return MOS_OK;
        }
        HostAudioQueue* q = HostAudioQueueFor(g_audio.active.source);
        if (q != NULL && q->count > 0 && q->index + 1 < q->count) {
            return HostAudioActivateEntry(g_audio.active.source, q->index + 1) ? MOS_OK
                                                                              : MOS_ERR_INVALID;
        }
        g_audio.active.state = MOS_AUDIO_PLAYBACK_IDLE;
        g_audio.active.position_ms = g_audio.active.duration_ms;
        g_audio.obs_ready = true;
        HostAudioBump();
        return MOS_OK;
    }
    if (g_audio.active.duration_ms != 0 &&
        position_ms > g_audio.active.duration_ms) position_ms = g_audio.active.duration_ms;
    g_audio.active.position_ms = position_ms;
    HostAudioBump();
    return MOS_OK;
}

static int32_t MockAudioVolume(void* h, int32_t percent) {
    (void)h;
    printf("  audio_volume %d\n", (int)percent);
    if (percent < 0 || percent > 100) return MOS_ERR_INVALID;
    if (g_audio.active.volume != percent) {
        g_audio.active.volume = percent;
        HostAudioBump();
    }
    return MOS_OK;
}

static int32_t MockAudioRoute(void* h, uint32_t route) {
    (void)h;
    printf("  audio_route %u\n", (unsigned)route);
    if (route != MOS_AUDIO_ROUTE_LOCAL && route != MOS_AUDIO_ROUTE_BT) {
        return MOS_ERR_INVALID;
    }
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (g_audio.active.route != route) {
        g_audio.active.route = route;
        HostAudioBump();
    }
    return MOS_OK;
}

static int32_t MockAudioInfo(void* h, mos_audio_info_t* out) {
    (void)h;
    if (out == NULL) return MOS_ERR_INVALID;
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

static mos_result_t MockAudioSessionInfo(void* h, mos_audio_session_t* out,
                                         uint32_t out_size) {
    (void)h;
    printf("  audio_session_info\n");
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
    const HostAudioTrack* t = &g_audio.active;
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
    /* Deterministic logger backend, matching simulator acknowledgement:
     * the first successful poll exposes STARTING, the next sees PLAYING. */
    if (t->source != MOS_AUDIO_SOURCE_NONE && !g_audio.obs_ready && !g_audio.obs_error) {
        g_audio.obs_ready = true;
        HostAudioBump();
    }
    return MOS_OK;
}

static mos_result_t MockAudioRestoreMusic(void* h) {
    (void)h;
    printf("  audio_restore_music\n");
    if (!g_audio.music_available) return MOS_ERR_INVALID;
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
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
    HostAudioBump();
    return MOS_OK;
}

static int32_t MockAudioQueueSet(void* h, const mos_audio_queue_t* queue, uint32_t queue_size,
                                 uint32_t source, uint32_t flags) {
    (void)h;
    printf("  audio_queue_set      source=%u count=%u start=%u\n", (unsigned)source,
           queue != NULL ? (unsigned)queue->count : 0u,
           queue != NULL ? (unsigned)queue->start_index : 0u);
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
    HostAudioQueue* q = HostAudioQueueFor(source);
    if (q == NULL) return MOS_ERR_UNSUPPORTED;
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
    HostAudioQueue next;
    memset(&next, 0, sizeof(next));
    next.count = queue->count;
    next.index = queue->count > 0 ? queue->start_index : 0;
    for (uint32_t i = 0; i < queue->count; ++i) {
        if (queue->paths[i][0] == '\0' ||
            !HostTextFits(queue->paths[i], MOS_AUDIO_QUEUE_PATH_MAX)) {
            return MOS_ERR_INVALID;
        }
        char derived[MOS_AUDIO_QUEUE_TITLE_MAX + 1];
        const char* title = queue->titles[i];
        if (title[0] == '\0') {
            const char* base = queue->paths[i];
            const char* slash = strrchr(base, '/');
            if (slash != NULL) base = slash + 1;
            size_t n = 0;
            while (base[n] != '\0' && n + 1 < sizeof(derived)) ++n;
            memcpy(derived, base, n);
            derived[n] = '\0';
            title = derived;
        }
        if (!HostTextFits(title, MOS_AUDIO_QUEUE_TITLE_MAX)) return MOS_ERR_INVALID;
        snprintf(next.paths[i], sizeof(next.paths[i]), "%s", queue->paths[i]);
        snprintf(next.titles[i], sizeof(next.titles[i]), "%s", title);
    }
    *q = next;
    HostAudioBump();
    return MOS_OK;
}

static int32_t MockAudioQueueStart(void* h, uint32_t source, uint32_t index) {
    (void)h;
    printf("  audio_queue_start    source=%u index=%u\n", (unsigned)source, (unsigned)index);
    if (source < (uint32_t)MOS_AUDIO_SOURCE_MUSIC ||
        source > (uint32_t)MOS_AUDIO_SOURCE_VOICE) {
        return MOS_ERR_INVALID;
    }
    if (source == (uint32_t)MOS_AUDIO_SOURCE_VOICE) return MOS_ERR_UNSUPPORTED;
    HostAudioQueue* q = HostAudioQueueFor(source);
    if (q == NULL || q->count == 0 || index >= q->count) return MOS_ERR_INVALID;
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
    return HostAudioActivateEntry(source, index) ? MOS_OK : MOS_ERR_INVALID;
}

static mos_result_t MockAudioQueueInfo(void* h, mos_audio_queue_info_t* out, uint32_t out_size) {
    (void)h;
    printf("  audio_queue_info\n");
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
    HostAudioQueue* q = HostAudioQueueFor(g_audio.active.source);
    if (q != NULL) {
        snap.count = q->count;
        snap.index = q->index;
    }
    *out = snap;
    return MOS_OK;
}

static mos_result_t MockAudioNextPrev(bool next) {
    HostAudioQueue* q = HostAudioQueueFor(g_audio.active.source);
    if (q == NULL || q->count == 0) {
        printf("  audio_%s: unsupported (no owned queue)\n", next ? "next" : "prev");
        return MOS_ERR_UNSUPPORTED;
    }
    if (g_audio.interruptions != 0) return MOS_ERR_BUSY;
    if (next ? (q->index + 1 >= q->count) : (q->index == 0)) return MOS_ERR_INVALID;
    const uint32_t target = next ? q->index + 1 : q->index - 1;
    if (!HostAudioActivateEntry(g_audio.active.source, target)) return MOS_ERR_INVALID;
    if (next) ++g_audio.next_request;
    else ++g_audio.prev_request;
    printf("  audio_%s            index=%u\n", next ? "next" : "prev", (unsigned)target);
    return MOS_OK;
}

static mos_result_t MockAudioNext(void* h) {
    (void)h;
    return MockAudioNextPrev(true);
}

static mos_result_t MockAudioPrev(void* h) {
    (void)h;
    return MockAudioNextPrev(false);
}

/* ------------------------------------------------- microphone capture */
/* Deterministic microphone mock (P1-04): start/info/pause/stop, a WAV byte
 * clock (elapsed_ms * 32 bytes) and scripted storage failures. A capture path
 * containing "nosd" fails ENOENT, "full" EIO, "denied" DENIED, "busy" EBUSY,
 * ".err" starts then stops as ERROR "storage write failed". Level is a
 * deterministic non-zero value advancing with elapsed time. */
typedef struct {
    int state;
    char path[MOS_MICROPHONE_PATH_MAX + 1];
    uint32_t elapsed_ms;
    uint32_t level;
    uint32_t flags;
    char error[MOS_MICROPHONE_ERROR_MAX + 1];
    bool active;
} HostMicState;

static HostMicState g_mic;

static void HostMicReset(void) {
    memset(&g_mic, 0, sizeof(g_mic));
    g_mic.state = MOS_MICROPHONE_IDLE;
}

static int32_t HostMicStart(const char* path, uint32_t flags) {
    printf("  audio_mic_start path=\"%s\" flags=%u\n", path != NULL ? path : "(null)",
           (unsigned)flags);
    if (path == NULL || path[0] == '\0' || flags != 0 ||
        !HostTextFits(path, MOS_MICROPHONE_PATH_MAX)) return MOS_ERR_INVALID;
    if (strstr(path, "nosd") != NULL) return MOS_ERR_IO;
    if (strstr(path, "full") != NULL) return MOS_ERR_IO;
    if (strstr(path, "denied") != NULL) return MOS_ERR_DENIED;
    if (strstr(path, "busy") != NULL) return MOS_ERR_BUSY;
    if (g_mic.active) return MOS_ERR_BUSY;
    memset(&g_mic, 0, sizeof(g_mic));
    snprintf(g_mic.path, sizeof(g_mic.path), "%s", path);
    g_mic.state = MOS_MICROPHONE_RECORDING;
    g_mic.active = true;
    return MOS_OK;
}

static int32_t MockMicStart(void* h, const char* path, uint32_t flags) {
    (void)h;
    return HostMicStart(path, flags);
}

static int32_t MockMicInfo(void* h, mos_microphone_info_t* out, uint32_t out_size) {
    (void)h;
    printf("  audio_mic_info\n");
    if (out == NULL || out_size < (uint32_t)sizeof(mos_microphone_info_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_MICROPHONE_INFO_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_microphone_info_t) ||
        out->struct_size != out_size) return MOS_ERR_INVALID;
    if (g_mic.active && g_mic.state == MOS_MICROPHONE_RECORDING) {
        if (g_mic.elapsed_ms < MOS_MICROPHONE_MAX_MS) {
            g_mic.elapsed_ms += 40;
            if (g_mic.elapsed_ms > MOS_MICROPHONE_MAX_MS) g_mic.elapsed_ms = MOS_MICROPHONE_MAX_MS;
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

static int32_t MockMicPause(void* h, bool paused) {
    (void)h;
    printf("  audio_mic_pause %d\n", paused ? 1 : 0);
    if (!g_mic.active) return MOS_ERR_INVALID;
    g_mic.state = paused ? MOS_MICROPHONE_PAUSED : MOS_MICROPHONE_RECORDING;
    return MOS_OK;
}

static int32_t MockMicStop(void* h) {
    (void)h;
    printf("  audio_mic_stop\n");
    if (g_mic.active) {
        g_mic.active = false;
        g_mic.state = MOS_MICROPHONE_FINISHED;
        g_mic.level = 0;
        g_mic.error[0] = '\0';
    }
    return MOS_OK; /* idempotent */
}

static struct mos_api g_api = {
    .abi_version = MOS_ABI_VERSION,
    .struct_size = sizeof(struct mos_api),
    .caps = MOS_CAP_UI | MOS_CAP_FONTS | MOS_CAP_TOUCH | MOS_CAP_KEYBOARD | MOS_CAP_STORAGE |
            MOS_CAP_CANVAS | MOS_CAP_NOTIFY | MOS_CAP_DIALOGS | MOS_CAP_SECRETS |
            MOS_CAP_READING_CONTEXT | MOS_CAP_INTENTS | MOS_CAP_INTENT_NOTE_HANDOFF | MOS_CAP_AUDIO |
            MOS_CAP_AUDIO_SESSION | MOS_CAP_AUDIO_QUEUE | MOS_CAP_LOCAL_TIME |
            MOS_CAP_MICROPHONE,
    .language = "en-US",
    .width = 680,
    .height = 1212,
    .host_context = NULL,
    .root = MockRoot,
    .label = MockLabel,
    .button = MockButton,
    .text_area = MockTextArea,
    .list = MockList,
    .list_row_add = MockListRow,
    .image = MockImage,
    .canvas = MockCanvas,
    .set_text = MockSetText,
    .get_text = MockGetText,
    .set_style = MockSetStyle,
    .set_enabled = MockSetEnabled,
    .set_visible = MockSetVisible,
    .set_rect = MockSetRect,
    .clear = MockClear,
    .destroy = MockDestroy,
    .invalidate = MockInvalidate,
    .get_cursor = MockGetCursor,
    .set_cursor = MockSetCursor,
    .insert_text = MockInsertText,
    .replace_text = MockReplaceText,
    .focus = MockFocus,
    .show_keyboard = MockShowKeyboard,
    .dialog_message = MockDialogMessage,
    .dialog_confirm = MockDialogConfirm,
    .toast = MockToast,
    .font_load = MockFontLoad,
    .font_free = MockFontFree,
    .text_measure = MockTextMeasure,
    .text_wrap = MockTextWrap,
    .canvas_clear = MockCanvasClear,
    .canvas_pixel = MockCanvasPixel,
    .canvas_line = MockCanvasLine,
    .canvas_rect = MockCanvasRect,
    .canvas_text = MockCanvasText,
    .canvas_blit = MockCanvasBlit,
    .canvas_commit = MockCanvasCommit,
    .file_open = MockFileOpen,
    .file_read = MockFileRead,
    .file_write = MockFileWrite,
    .file_seek = MockFileSeek,
    .file_size = MockFileSize,
    .file_close = MockFileClose,
    .file_truncate = MockFileTruncate,
    .file_remove = MockFileRemove,
    .file_rename = MockFileRename,
    .dir_list = MockDirList,
    .shared_read = MockSharedRead,
    .time_epoch = MockTime,
    .battery_percent = MockBattery,
    .notify = MockNotify,
    .vibrate = MockVibrate,
    .keep_awake = MockKeepAwake,
    .exit = MockExit,
    .setting_get = MockSettingGet,
    .setting_set = MockSettingSet,
    .task_spawn = MockTaskSpawn,
    .task_join = MockTaskJoin,
    .mutex_create = MockMutexCreate,
    .mutex_lock = MockMutexLock,
    .mutex_unlock = MockMutexUnlock,
    .sleep_ms = MockSleep,
    .http_request = MockHttp,
    /* --- ABI 2.1 (appended; apps gate with MOS_HAS_FIELD) --- */
    .display_refresh = MockDisplayRefresh,
    .dir_create = MockDirCreate,
    .shared_read_at = MockSharedReadAt,
    .secret_set = MockSecretSet,
    .secret_get = MockSecretGet,
    .secret_remove = MockSecretRemove,
    .font_count = MockFontCount,
    .font_name = MockFontName,
    .font_available = MockFontAvailable,
    .http_request_ex = MockHttpEx,
    .reading_context_get = MockReadingContextGet,
    .intent_submit = MockIntentSubmit,
    .intent_status = MockIntentStatus,
    .intent_take = MockIntentTake,
    .intent_finish = MockIntentFinish,
    /* --- audio session (P1-03) --- */
    .audio_play = MockAudioPlay,
    .audio_pause = MockAudioPause,
    .audio_resume = MockAudioResume,
    .audio_stop = MockAudioStop,
    .audio_seek_ms = MockAudioSeek,
    .audio_volume = MockAudioVolume,
    .audio_route = MockAudioRoute,
    .audio_info = MockAudioInfo,
    .audio_play_session = MockAudioPlaySession,
    .audio_session_info = MockAudioSessionInfo,
    .audio_restore_music = MockAudioRestoreMusic,
    .audio_next = MockAudioNext,
    .audio_prev = MockAudioPrev,
    .audio_queue_set = MockAudioQueueSet,
    .audio_queue_start = MockAudioQueueStart,
    .audio_queue_info = MockAudioQueueInfo,
    .local_time_snapshot = MockLocalTimeSnapshot,
    /* --- microphone capture (P1-04) --- */
    .audio_mic_start = MockMicStart,
    .audio_mic_info = MockMicInfo,
    .audio_mic_pause = MockMicPause,
    .audio_mic_stop = MockMicStop,
};

int main(void) {
    HostAudioReset();
    HostMicReset();
    char* argv[1] = {(char*)&g_api};
    printf("mos_host: ABI %d, %dx%d, caps=0x%llx\n", MOS_ABI_VERSION, g_api.width, g_api.height,
           (unsigned long long)g_api.caps);
    int rc = mos_app_main(1, argv);
    printf("mos_app_main -> %d\n", rc);
    if (g_last_button_cb != NULL) {
        printf("simulate tap:\n");
        g_last_button_cb(NULL, MOS_EVENT_CLICK, NULL, g_last_button_ctx);
    }
    return rc == 0 ? 0 : 1;
}
