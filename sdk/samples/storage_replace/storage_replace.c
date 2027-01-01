/*
 * storage_replace â€” P1-08 public-ABI sample.
 *
 * Demonstrates the existing save flow unchanged at the ABI level:
 * write a complete sibling temp (note.tmp), then file_rename(note.tmp, note.txt).
 * The runtime performs safe replacement of an existing regular target (FAT
 * rename cannot overwrite), preserves the previous complete bytes on failure,
 * and recovers interrupted replacements before storage access.
 *
 * This app intentionally does NOT unlink or truncate the live note.txt. It
 * keeps note.tmp on rename failure and reports the failure instead of
 * deleting either file.
 */
#include "mos_api.h"

static const struct mos_api* api;
static void* status;
static void* note_view;

static const char k_note[] = "note.txt";
static const char k_temp[] = "note.tmp";

static int32_t StrLen(const char* text) {
    int32_t n = 0;
    while (text != NULL && text[n] != '\0') {
        ++n;
    }
    return n;
}

static bool StrEq(const char* a, const char* b) {
    int32_t i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return false;
        }
        ++i;
    }
    return a[i] == b[i];
}

static void CopyText(char* out, int32_t cap, const char* text) {
    int32_t i = 0;
    if (out == NULL || cap <= 0) {
        return;
    }
    while (i + 1 < cap && text != NULL && text[i] != '\0') {
        out[i] = text[i];
        ++i;
    }
    out[i] = '\0';
}

static bool ReadText(const char* path, char* out, int32_t cap) {
    void* host = api->host_context;
    void* file = api->file_open(host, path, MOS_FILE_READ);
    if (file == NULL) {
        out[0] = '\0';
        return false;
    }
    int32_t got = api->file_read(host, file, out, (uint32_t)(cap - 1));
    api->file_close(host, file);
    if (got < 0) {
        out[0] = '\0';
        return false;
    }
    out[got] = '\0';
    return true;
}

static bool WriteTemp(const char* text) {
    void* host = api->host_context;
    int32_t len = StrLen(text);
    void* file = api->file_open(host, k_temp,
                                MOS_FILE_WRITE | MOS_FILE_CREATE | MOS_FILE_TRUNCATE);
    if (file == NULL) {
        return false;
    }
    int32_t written = 0;
    while (written < len) {
        int32_t n = api->file_write(host, file, text + written,
                                    (uint32_t)(len - written));
        if (n <= 0) {
            api->file_close(host, file);
            return false;
        }
        written += n;
    }
    api->file_close(host, file);
    return true;
}

static void Refresh(void) {
    void* host = api->host_context;
    static char current[128];
    static char line[160];
    if (!ReadText(k_note, current, (int32_t)sizeof(current))) {
        CopyText(line, (int32_t)sizeof(line), "note.txt: (missing)");
    } else {
        CopyText(line, (int32_t)sizeof(line), "note.txt: ");
        int32_t at = StrLen(line);
        CopyText(line + at, (int32_t)(sizeof(line) - (uint32_t)at), current);
    }
    api->set_text(host, note_view, line);
}

static bool Save(const char* text) {
    void* host = api->host_context;
    static char verify[128];
    if (!WriteTemp(text)) {
        api->set_text(host, status, "temp write failed; previous note kept");
        return false;
    }
    mos_result_t rc = api->file_rename(host, k_temp, k_note);
    if (rc != MOS_OK) {
        /* Keep note.tmp and the previous complete note.txt; do not unlink the
         * live destination to force a rename. */
        api->set_text(host, status, "replace failed; previous note kept");
        return false;
    }
    if (!ReadText(k_note, verify, (int32_t)sizeof(verify)) || !StrEq(verify, text)) {
        api->set_text(host, status, "verify failed");
        return false;
    }
    /* Self-rename is a successful no-op and must retain the complete bytes. */
    if (api->file_rename(host, k_note, k_note) != MOS_OK ||
        !ReadText(k_note, verify, (int32_t)sizeof(verify)) || !StrEq(verify, text)) {
        api->set_text(host, status, "self-rename verify failed");
        return false;
    }
    api->set_text(host, status, "saved replacement");
    Refresh();
    return true;
}

static void OnSaveA(void* widget, mos_event_t event, void* data, void* context) {
    (void)widget;
    (void)data;
    (void)context;
    if (event == MOS_EVENT_CLICK) {
        Save("version-A complete save\n");
    }
}

static void OnSaveB(void* widget, mos_event_t event, void* data, void* context) {
    (void)widget;
    (void)data;
    (void)context;
    if (event == MOS_EVENT_CLICK) {
        Save("version-B complete save\n");
    }
}

int mos_app_main(int argc, char** argv) {
    if (argc != 1 || argv == NULL || argv[0] == NULL) {
        return 1;
    }
    api = (const struct mos_api*)argv[0];
    if (api->abi_version != MOS_ABI_VERSION || !MOS_HAS_FIELD(api, file_rename) ||
        (api->caps & (MOS_CAP_UI | MOS_CAP_STORAGE)) !=
            (MOS_CAP_UI | MOS_CAP_STORAGE)) {
        return 2;
    }
    void* host = api->host_context;
    void* root = api->root(host);
    int32_t width = api->width;
    int32_t height = api->height;

    mos_rect_t title = {20, 16, width - 40, 30};
    api->label(host, root, title, "Storage replace sample");

    mos_rect_t note_rect = {20, 64, width - 40, 120};
    note_view = api->label(host, root, note_rect, "");

    mos_rect_t status_rect = {20, 200, width - 40, 40};
    status = api->label(host, root, status_rect, "ready");

    int32_t y = height - 76;
    int32_t bw = (width - 40) / 2;
    mos_rect_t rect_a = {20, y, bw, 52};
    mos_rect_t rect_b = {20 + bw, y, bw, 52};
    api->button(host, root, rect_a, "Save A", OnSaveA, NULL);
    api->button(host, root, rect_b, "Save B", OnSaveB, NULL);

    Refresh();
    return 0;
}
