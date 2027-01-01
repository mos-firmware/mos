/*
 * editor_demo — a text area with a caret, app-scoped storage and a real save.
 *
 * Shows the editing half of the ABI: text_area, get_text/set_text, caret
 * get/set, per-widget CHANGED events, and an atomic save through
 * file_open/file_write/file_rename into the app's private data folder.
 *
 * Freestanding: no libc. Storage paths are relative to the app root.
 */
#include "mos_api.h"

static const struct mos_api* api;
static void* area;
static void* status;
static void* host_ref;

static const char k_save_path[] = "note.txt";
static const char k_temp_path[] = "note.tmp";
static const char k_draft_path[] = "drafts/note.txt";
static const char k_welcome[] =
    "Mos editor\n"
    "\n"
    "This text lives in the app's own data folder.\n"
    "Tap Save to write note.txt, Clear to empty it.\n"
    "Caret movement uses get_cursor/set_cursor.\n";

static int32_t StrLen(const char* text) {
    int32_t n = 0;
    while (text != NULL && text[n] != '\0') {
        ++n;
    }
    return n;
}

static void Itoa(char* out, int32_t value) {
    char digits[12];
    int32_t n = 0;
    if (value < 0) {
        *out++ = '-';
        value = -value;
    }
    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value > 0 && n < (int32_t)sizeof(digits));
    while (n > 0) {
        *out++ = digits[--n];
    }
    *out = '\0';
}

static void Append(char* out, int32_t* at, const char* text) {
    while (*text != '\0') {
        out[(*at)++] = *text++;
    }
    out[*at] = '\0';
}

static void UpdateStatus(void) {
    void* host = api->host_context;
    const char* text = api->get_text(host, area);
    char line[64];
    int32_t n = 0;
    Append(line, &n, "bytes ");
    Itoa(line + n, StrLen(text));
    n = StrLen(line);
    Append(line, &n, " / caret ");
    Itoa(line + n, api->get_cursor(host, area));
    n = StrLen(line);
    /* ABI 2.1 font enumeration, feature-checked like any appended field. */
    if (MOS_HAS_FIELD(api, font_count)) {
        Append(line, &n, " / fonts ");
        Itoa(line + n, api->font_count(host));
    }
    api->set_text(host, status, line);
}

static void Load(void) {
    void* host = api->host_context;
    void* file = api->file_open(host, k_save_path, MOS_FILE_READ);
    if (file == NULL) {
        api->set_text(host, area, k_welcome);
        api->set_cursor(host, area, StrLen(k_welcome));
        return;
    }
    int64_t size = api->file_size(host, file);
    if (size <= 0 || size > 4000) {
        api->file_close(host, file);
        api->set_text(host, area, k_welcome);
        return;
    }
    static char buffer[4001];
    int32_t got = api->file_read(host, file, buffer, (uint32_t)size);
    api->file_close(host, file);
    if (got <= 0) {
        api->set_text(host, area, k_welcome);
        return;
    }
    buffer[got] = '\0';
    api->set_text(host, area, buffer);
    api->set_cursor(host, area, got);
}

/* Write a whole buffer through the ABI (a short write is retried). */
static bool WriteFile(const char* path, const char* text, int32_t len) {
    void* host = api->host_context;
    void* file = api->file_open(host, path, MOS_FILE_WRITE | MOS_FILE_CREATE | MOS_FILE_TRUNCATE);
    if (file == NULL) {
        return false;
    }
    int32_t written = 0;
    while (written < len) {
        int32_t n = api->file_write(host, file, text + written, (uint32_t)(len - written));
        if (n <= 0) {
            api->file_close(host, file);
            return false;
        }
        written += n;
    }
    api->file_close(host, file);
    return true;
}

/* Write note.tmp, then rename over note.txt: an interrupted save never
 * leaves a half-written note behind. */
static bool Save(void) {
    void* host = api->host_context;
    const char* text = api->get_text(host, area);
    int32_t len = StrLen(text);

    if (!WriteFile(k_temp_path, text, len)) {
        api->file_remove(host, k_temp_path);
        api->toast(host, "Write failed");
        return false;
    }
    if (api->file_rename(host, k_temp_path, k_save_path) != MOS_OK) {
        api->file_remove(host, k_temp_path);
        api->toast(host, "Save failed");
        return false;
    }

    /* ABI 2.1: keep a copy in drafts/, creating the folder if needed. */
    if (MOS_HAS_FIELD(api, dir_create) && api->dir_create(host, "drafts") == MOS_OK) {
        WriteFile(k_draft_path, text, len);
    }

    api->toast(host, "Saved note.txt");
    /* ABI 2.1: ask for a clean e-ink repaint now that the screen changed. */
    if (MOS_HAS_FIELD(api, display_refresh)) {
        api->display_refresh(host, MOS_REFRESH_CLEAN);
    }
    return true;
}

static void OnSave(void* widget, mos_event_t event, void* data, void* context) {
    (void)widget;
    (void)data;
    (void)context;
    if (event == MOS_EVENT_CLICK) {
        Save();
        UpdateStatus();
    }
}

static void OnClear(void* widget, mos_event_t event, void* data, void* context) {
    (void)widget;
    (void)data;
    (void)context;
    if (event == MOS_EVENT_CLICK) {
        api->set_text(api->host_context, area, "");
        api->set_cursor(api->host_context, area, 0);
        api->focus(api->host_context, area);
        UpdateStatus();
    }
}

static void OnLeft(void* widget, mos_event_t event, void* data, void* context) {
    (void)widget;
    (void)data;
    (void)context;
    if (event == MOS_EVENT_CLICK) {
        void* host = api->host_context;
        int32_t at = api->get_cursor(host, area);
        if (at > 0) {
            api->set_cursor(host, area, at - 1);
        }
        UpdateStatus();
    }
}

static void OnRight(void* widget, mos_event_t event, void* data, void* context) {
    (void)widget;
    (void)data;
    (void)context;
    if (event == MOS_EVENT_CLICK) {
        void* host = api->host_context;
        int32_t at = api->get_cursor(host, area);
        const char* text = api->get_text(host, area);
        int32_t len = StrLen(text);
        if (at < len) {
            api->set_cursor(host, area, at + 1);
        }
        UpdateStatus();
    }
}

static void OnArea(void* widget, mos_event_t event, void* data, void* context) {
    (void)widget;
    (void)data;
    (void)context;
    if (event == MOS_EVENT_CHANGED || event == MOS_EVENT_SUBMIT || event == MOS_EVENT_FOCUS) {
        UpdateStatus();
    }
}

int mos_app_main(int argc, char** argv) {
    if (argc != 1 || argv == NULL || argv[0] == NULL) {
        return 1;
    }
    api = (const struct mos_api*)argv[0];
    host_ref = api->host_context;
    if (api->abi_version != MOS_ABI_VERSION || !MOS_HAS_FIELD(api, replace_text) || !MOS_HAS_FIELD(api, file_rename) ||
        (api->caps & (MOS_CAP_UI | MOS_CAP_STORAGE)) != (MOS_CAP_UI | MOS_CAP_STORAGE)) {
        return 2;
    }

    void* host = host_ref;
    void* root = api->root(host);
    const int32_t width = api->width;
    const int32_t height = api->height;

    mos_rect_t title = {20, 16, width - 40, 30};
    api->label(host, root, title, "Editor");

    int32_t buttons_y = height - 64;
    mos_rect_t area_rect = {20, title.y + title.h + 8, width - 40, buttons_y - (title.y + title.h) - 44};
    area = api->text_area(host, root, area_rect, "", 4096, OnArea, NULL);
    if (area == NULL) {
        return 3;
    }

    mos_rect_t status_rect = {20, area_rect.y + area_rect.h + 6, width - 40, 22};
    status = api->label(host, root, status_rect, "0 bytes");

    int32_t gap = 12;
    int32_t button_w = (width - 40 - gap * 3) / 4;
    mos_rect_t save_rect = {20, buttons_y, button_w, 52};
    mos_rect_t clear_rect = {20 + button_w + gap, buttons_y, button_w, 52};
    mos_rect_t left_rect = {20 + (button_w + gap) * 2, buttons_y, button_w, 52};
    mos_rect_t right_rect = {20 + (button_w + gap) * 3, buttons_y, button_w, 52};
    api->button(host, root, save_rect, "Save", OnSave, NULL);
    api->button(host, root, clear_rect, "Clear", OnClear, NULL);
    api->button(host, root, left_rect, "<", OnLeft, NULL);
    api->button(host, root, right_rect, ">", OnRight, NULL);

    Load();
    api->focus(host, area);
    api->show_keyboard(host, area, true);
    UpdateStatus();
    return 0;
}
