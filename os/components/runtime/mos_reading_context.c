/* Runtime-owned reading-context store and optional <book>.book.json identity.
 *
 * No LVGL or vendor types live here. Publishers (native mReader/shell) call
 * the hooks in os/interfaces/mos_reading_context.h; apps read through the
 * permission-gated ABI wrapper in mos_abi.c.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "mos_json.h"
#include "mos_reading_context.h"
#include "mos_rt.h"

#define RCTX_PATH_MAX 600
#define RCTX_SIDECAR_MAX 8192
#define RCTX_SCAN_LIMIT 256

static SemaphoreHandle_t s_ctx_lock;
static mos_reading_context_t s_ctx;
static uint32_t s_revision;
static bool s_text_truncated;
static bool s_quote_truncated;

/* Called by runtime initialization before publishers/app tasks can run. Never
 * allocate lazily from concurrent query/publisher tasks, and never fall back to
 * unlocked access if allocation failed. */
bool mos_reading_context_init(void) {
    if (s_ctx_lock != NULL) return true;
    s_ctx_lock = xSemaphoreCreateMutex();
    return s_ctx_lock != NULL;
}

bool mos_reading_context_ready(void) { return s_ctx_lock != NULL; }

static bool lock_ctx(void) {
    return s_ctx_lock != NULL && xSemaphoreTake(s_ctx_lock, portMAX_DELAY) == pdTRUE;
}

static void unlock_ctx(void) {
    if (s_ctx_lock != NULL) {
        xSemaphoreGive(s_ctx_lock);
    }
}

/* --------------------------------------------------------------- helpers */

static bool book_id_valid_n(const char* id, size_t len) {
    if (id == NULL || len == 0 || len > MOS_READING_CONTEXT_BOOK_ID_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)id[i];
        const bool lower = c >= 'a' && c <= 'z';
        const bool digit = c >= '0' && c <= '9';
        if (i == 0) {
            if (!lower && !digit) {
                return false;
            }
            continue;
        }
        if (!lower && !digit && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

static bool book_id_valid(const char* id) {
    return id != NULL && book_id_valid_n(id, strlen(id));
}

/* Copy at most cap-1 bytes, never splitting a UTF-8 code point. */
static void copy_bounded(char* dst, size_t cap, const char* src, bool* truncated) {
    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    const size_t len = strlen(src);
    if (len < cap) {
        memcpy(dst, src, len + 1);
        return;
    }
    size_t cut = cap - 1;
    while (cut > 0 && (((unsigned char)src[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    memcpy(dst, src, cut);
    dst[cut] = '\0';
    if (truncated != NULL) {
        *truncated = true;
    }
}

static bool context_equal(const mos_reading_context_t* a, const mos_reading_context_t* b) {
    return a->flags == b->flags && a->chapter_index == b->chapter_index &&
           a->page == b->page && a->percent_x10 == b->percent_x10 && a->offset == b->offset &&
           strcmp(a->book_id, b->book_id) == 0 && strcmp(a->title, b->title) == 0 &&
           strcmp(a->author, b->author) == 0 && strcmp(a->chapter_title, b->chapter_title) == 0 &&
           strcmp(a->quote, b->quote) == 0;
}

static void clear_locked(void) {
    const bool had_state = (s_ctx.flags & MOS_READING_CTX_ACTIVE) != 0 || s_ctx.flags != 0 ||
                           s_ctx.quote[0] != '\0' || s_ctx.book_id[0] != '\0' ||
                           s_ctx.title[0] != '\0' || s_ctx.author[0] != '\0' ||
                           s_ctx.chapter_title[0] != '\0';
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.struct_size = (uint32_t)sizeof(s_ctx);
    s_ctx.version = MOS_READING_CONTEXT_VERSION;
    s_text_truncated = false;
    s_quote_truncated = false;
    if (had_state) {
        ++s_revision;
    }
}

/* ---------------------------------------------------------- public store */

void mos_reading_context_publish(const mos_reading_context_update_t* update) {
    if (update == NULL) {
        return;
    }
    mos_reading_context_t cand;
    memset(&cand, 0, sizeof(cand));
    cand.struct_size = (uint32_t)sizeof(cand);
    cand.version = MOS_READING_CONTEXT_VERSION;
    cand.flags = MOS_READING_CTX_ACTIVE;
    cand.chapter_index = -1;
    cand.page = -1;
    cand.percent_x10 = -1;
    cand.offset = -1;

    bool text_trunc = false;
    if (update->book_id != NULL && book_id_valid(update->book_id)) {
        copy_bounded(cand.book_id, sizeof(cand.book_id), update->book_id, NULL);
        if (cand.book_id[0] != '\0') {
            cand.flags |= MOS_READING_CTX_HAS_BOOK_ID;
        }
    }
    copy_bounded(cand.title, sizeof(cand.title), update->title, &text_trunc);
    copy_bounded(cand.author, sizeof(cand.author), update->author, &text_trunc);
    copy_bounded(cand.chapter_title, sizeof(cand.chapter_title), update->chapter_title, &text_trunc);
    if (update->chapter_index >= 0) {
        cand.chapter_index = update->chapter_index;
        cand.flags |= MOS_READING_CTX_HAS_CHAPTER;
    }
    if (update->page >= 1) {
        cand.page = update->page;
        cand.flags |= MOS_READING_CTX_HAS_PAGE;
    }
    if (update->offset >= 0) {
        cand.offset = update->offset;
        cand.flags |= MOS_READING_CTX_HAS_OFFSET;
    }
    if (update->percent_x10 >= 0 && update->percent_x10 <= 1000) {
        cand.percent_x10 = update->percent_x10;
        cand.flags |= MOS_READING_CTX_HAS_PERCENT;
    }

    if (!lock_ctx()) return;
    const bool was_active = (s_ctx.flags & MOS_READING_CTX_ACTIVE) != 0;
    const bool position_changed =
        !was_active || strcmp(s_ctx.book_id, cand.book_id) != 0 ||
        strcmp(s_ctx.title, cand.title) != 0 || strcmp(s_ctx.author, cand.author) != 0 ||
        strcmp(s_ctx.chapter_title, cand.chapter_title) != 0 ||
        s_ctx.chapter_index != cand.chapter_index || s_ctx.page != cand.page ||
        s_ctx.offset != cand.offset || s_ctx.percent_x10 != cand.percent_x10;
    bool quote_trunc = false;
    if (!position_changed && (s_ctx.flags & MOS_READING_CTX_HAS_QUOTE) != 0) {
        memcpy(cand.quote, s_ctx.quote, sizeof(cand.quote));
        cand.flags |= MOS_READING_CTX_HAS_QUOTE;
        quote_trunc = s_quote_truncated;
    }
    if (text_trunc || quote_trunc) {
        cand.flags |= MOS_READING_CTX_TRUNCATED;
    }
    if (!context_equal(&s_ctx, &cand)) {
        s_ctx = cand;
        s_text_truncated = text_trunc;
        s_quote_truncated = quote_trunc;
        ++s_revision;
    }
    unlock_ctx();
}

void mos_reading_context_set_quote(const char* quote) {
    if (!lock_ctx()) return;
    if ((s_ctx.flags & MOS_READING_CTX_ACTIVE) == 0) {
        unlock_ctx();
        return;
    }
    char cand[MOS_READING_CONTEXT_QUOTE_MAX + 1] = {0};
    bool quote_trunc = false;
    if (quote == NULL || quote[0] == '\0') {
        cand[0] = '\0';
    } else {
        copy_bounded(cand, sizeof(cand), quote, &quote_trunc);
    }
    if (strcmp(s_ctx.quote, cand) != 0 || quote_trunc != s_quote_truncated) {
        memcpy(s_ctx.quote, cand, sizeof(s_ctx.quote));
        s_quote_truncated = quote_trunc;
        if (cand[0] != '\0') {
            s_ctx.flags |= MOS_READING_CTX_HAS_QUOTE;
        } else {
            s_ctx.flags &= ~MOS_READING_CTX_HAS_QUOTE;
        }
        if (s_text_truncated || s_quote_truncated) {
            s_ctx.flags |= MOS_READING_CTX_TRUNCATED;
        } else {
            s_ctx.flags &= ~MOS_READING_CTX_TRUNCATED;
        }
        ++s_revision;
    }
    unlock_ctx();
}

void mos_reading_context_clear(void) {
    if (!lock_ctx()) return;
    clear_locked();
    unlock_ctx();
}

mos_result_t mos_reading_context_copy(mos_reading_context_t* out, uint32_t out_size) {
    if (out == NULL) {
        return MOS_ERR_INVALID;
    }
    if (out_size < (uint32_t)sizeof(mos_reading_context_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_READING_CONTEXT_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_reading_context_t) || out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    if (!lock_ctx()) return MOS_ERR_UNSUPPORTED;
    memcpy(out, &s_ctx, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_READING_CONTEXT_VERSION;
    out->revision = s_revision;
    out->reserved = 0;
    unlock_ctx();
    return MOS_OK;
}

/* ------------------------------------------------------- identity sidecar */

static bool sidecar_path_for(const char* book_path, char* out, size_t cap) {
    if (book_path == NULL || out == NULL || cap == 0) {
        return false;
    }
    int n = snprintf(out, cap, "%s.book.json", book_path);
    return n > 0 && (size_t)n < cap;
}

static bool parse_sidecar_text(const char* text, size_t len, mos_reading_identity_t* out) {
    mos_json_doc_t* doc = (mos_json_doc_t*)mos_rt_alloc(sizeof(*doc));
    if (doc == NULL) {
        return false;
    }
    memset(doc, 0, sizeof(*doc));
    bool ok = false;
    const int32_t root = mos_json_parse(doc, text, len);
    if (root >= 0 && doc->nodes[root].type == MOS_JSON_OBJECT) {
        bool bad = false;
        int32_t node = mos_json_member(doc, root, "version");
        if (node >= 0) {
            int64_t version = 0;
            if (doc->nodes[node].type != MOS_JSON_NUMBER || !doc->nodes[node].is_int ||
                !mos_json_int(doc, node, &version) || version != 1) {
                bad = true;
            }
        }
        char id[MOS_READING_CONTEXT_BOOK_ID_MAX + 1];
        id[0] = '\0';
        if (!bad) {
            node = mos_json_member(doc, root, "book_id");
            uint32_t id_len = 0;
            const char* raw = node >= 0 ? mos_json_string(doc, node, &id_len) : NULL;
            if (raw == NULL || id_len == 0 || id_len > MOS_READING_CONTEXT_BOOK_ID_MAX ||
                strlen(raw) != id_len || !book_id_valid_n(raw, id_len)) {
                bad = true;
            } else {
                memcpy(id, raw, id_len);
                id[id_len] = '\0';
            }
        }
        bool has_title = false;
        bool has_author = false;
        bool truncated = false;
        char title[MOS_READING_CONTEXT_TITLE_MAX + 1];
        char author[MOS_READING_CONTEXT_AUTHOR_MAX + 1];
        title[0] = '\0';
        author[0] = '\0';
        if (!bad) {
            node = mos_json_member(doc, root, "title");
            if (node >= 0) {
                uint32_t n = 0;
                const char* value = mos_json_string(doc, node, &n);
                if (value == NULL || strlen(value) != n) {
                    bad = true;
                } else if (n > 0) {
                    copy_bounded(title, sizeof(title), value, &truncated);
                    has_title = true;
                }
            }
            node = mos_json_member(doc, root, "author");
            if (!bad && node >= 0) {
                uint32_t n = 0;
                const char* value = mos_json_string(doc, node, &n);
                if (value == NULL || strlen(value) != n) {
                    bad = true;
                } else if (n > 0) {
                    copy_bounded(author, sizeof(author), value, &truncated);
                    has_author = true;
                }
            }
        }
        if (!bad) {
            memset(out, 0, sizeof(*out));
            out->has_id = true;
            out->has_title = has_title;
            out->has_author = has_author;
            out->truncated = truncated;
            memcpy(out->book_id, id, sizeof(out->book_id));
            memcpy(out->title, title, sizeof(out->title));
            memcpy(out->author, author, sizeof(out->author));
            ok = true;
        }
    }
    mos_rt_free(doc);
    return ok;
}

static bool read_sidecar_path(const char* path, mos_reading_identity_t* out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (path == NULL || out == NULL) {
        return false;
    }
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    char* buffer = (char*)mos_rt_alloc(RCTX_SIDECAR_MAX + 1);
    if (buffer == NULL) {
        fclose(file);
        return false;
    }
    const size_t got = fread(buffer, 1, RCTX_SIDECAR_MAX + 1, file);
    const bool read_err = ferror(file) != 0;
    fclose(file);
    bool ok = false;
    if (!read_err && got > 0 && got <= RCTX_SIDECAR_MAX) {
        buffer[got] = '\0';
        ok = parse_sidecar_text(buffer, got, out);
    }
    mos_rt_free(buffer);
    return ok;
}

bool mos_reading_identity_read(const char* book_path, mos_reading_identity_t* out) {
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (book_path == NULL || book_path[0] == '\0') {
        return false;
    }
    char path[RCTX_PATH_MAX];
    if (!sidecar_path_for(book_path, path, sizeof(path))) {
        return false;
    }
    return read_sidecar_path(path, out);
}

static bool path_in_user_books(const char* book_path) {
    char user_root[512];
    user_root[0] = '\0';
    mos_user_root_path(user_root, sizeof(user_root));
    if (user_root[0] == '\0') {
        return false;
    }
    char prefix[RCTX_PATH_MAX];
    int n = snprintf(prefix, sizeof(prefix), "%s/books/", user_root);
    if (n <= 0 || (size_t)n >= sizeof(prefix)) {
        return false;
    }
    if (strncmp(book_path, prefix, (size_t)n) != 0) {
        return false;
    }
    const char* rel = book_path + n;
    return mos_path_valid_rel(rel);
}

static uint64_t fnv1a_bytes(uint64_t hash, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static bool hash_book_file(const char* path, int64_t size, uint64_t* out) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    uint64_t hash = 1469598103934665603ULL;
    uint8_t buffer[4096];
    size_t got = fread(buffer, 1, sizeof(buffer), file);
    bool ok = !ferror(file);
    if (ok) {
        hash = fnv1a_bytes(hash, buffer, got);
    }
    if (ok && size > (int64_t)(sizeof(buffer) * 4)) {
        if (fseek(file, -4096, SEEK_END) != 0) {
            ok = false;
        } else {
            got = fread(buffer, 1, sizeof(buffer), file);
            if (ferror(file)) {
                ok = false;
            } else {
                hash = fnv1a_bytes(hash, buffer, got);
            }
        }
    }
    fclose(file);
    if (!ok) {
        return false;
    }
    uint64_t sz = size < 0 ? 0 : (uint64_t)size;
    hash = fnv1a_bytes(hash, (const uint8_t*)&sz, sizeof(sz));
    *out = hash;
    return true;
}

static bool ends_with(const char* text, const char* suffix) {
    const size_t n = strlen(text);
    const size_t m = strlen(suffix);
    return n >= m && strcmp(text + n - m, suffix) == 0;
}

static bool ends_with_ci(const char* text, const char* suffix) {
    const size_t n = strlen(text);
    const size_t m = strlen(suffix);
    if (n < m) {
        return false;
    }
    for (size_t i = 0; i < m; ++i) {
        char a = text[n - m + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

/* Returns 1 when found, 0 when complete scan found none, -1 scan incomplete. */
static int scan_dir_for_token(const char* dir, const char* token, int depth, int* scanned) {
    DIR* handle = opendir(dir);
    if (handle == NULL) {
        return errno == ENOENT ? 0 : -1;
    }
    int result = 0;
    struct dirent* entry = NULL;
    while (result == 0 && (entry = readdir(handle)) != NULL) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        if (++(*scanned) > RCTX_SCAN_LIMIT) {
            result = -1;
            break;
        }
        char child[RCTX_PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", dir, entry->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) {
            result = -1;
            break;
        }
        struct stat st;
        if (stat(child, &st) != 0) {
            result = -1; /* Cannot prove uniqueness across an unreadable entry. */
            break;
        }
        if (S_ISDIR(st.st_mode)) {
            if (depth < 4) {
                result = scan_dir_for_token(child, token, depth + 1, scanned);
            } else {
                result = -1; /* A skipped subtree is an incomplete scan. */
            }
            continue;
        }
        if (!S_ISREG(st.st_mode) || !ends_with(entry->d_name, "book.json")) {
            continue;
        }
        mos_reading_identity_t identity;
        if (read_sidecar_path(child, &identity) && identity.has_id &&
            strcmp(identity.book_id, token) == 0) {
            result = 1;
        }
    }
    closedir(handle);
    return result;
}

/* 1 in use, 0 free, -1 scan incomplete. */
static int token_in_use(const char* token, const char* user_root) {
    int scanned = 0;
    char dir[RCTX_PATH_MAX];
    int n = snprintf(dir, sizeof(dir), "%s/books", user_root);
    if (n <= 0 || (size_t)n >= sizeof(dir)) {
        return -1;
    }
    int result = scan_dir_for_token(dir, token, 0, &scanned);
    if (result != 0) {
        return result;
    }
    n = snprintf(dir, sizeof(dir), "%s/audiobooks", user_root);
    if (n <= 0 || (size_t)n >= sizeof(dir)) {
        return -1;
    }
    return scan_dir_for_token(dir, token, 0, &scanned);
}

static bool generate_unique_id(const char* book_path, int64_t size, char* out, size_t cap) {
    uint64_t hash = 0;
    if (!hash_book_file(book_path, size, &hash)) {
        return false;
    }
    char user_root[512];
    user_root[0] = '\0';
    mos_user_root_path(user_root, sizeof(user_root));
    if (user_root[0] == '\0') {
        return false;
    }
    for (int attempt = 0; attempt < 99; ++attempt) {
        char token[MOS_READING_CONTEXT_BOOK_ID_MAX + 1];
        int n;
        if (attempt == 0) {
            n = snprintf(token, sizeof(token), "book-%016llx", (unsigned long long)hash);
        } else {
            n = snprintf(token, sizeof(token), "book-%016llx-%d", (unsigned long long)hash,
                         attempt + 1);
        }
        if (n <= 0 || (size_t)n >= sizeof(token) || (size_t)n >= cap) {
            return false;
        }
        int used = token_in_use(token, user_root);
        if (used < 0) {
            return false;
        }
        if (used == 0) {
            memcpy(out, token, (size_t)n + 1);
            return true;
        }
    }
    return false;
}

static bool write_sidecar_safely(const char* book_path, const char* book_id) {
    char final_path[RCTX_PATH_MAX];
    if (!sidecar_path_for(book_path, final_path, sizeof(final_path))) {
        return false;
    }
    char temp_path[RCTX_PATH_MAX];
    const char* slash = strrchr(book_path, '/');
    int n;
    if (slash != NULL) {
        const int dir_len = (int)(slash - book_path);
        n = snprintf(temp_path, sizeof(temp_path), "%.*s/.%s.book.json.tmp", dir_len, book_path,
                     slash + 1);
    } else {
        n = snprintf(temp_path, sizeof(temp_path), ".%s.book.json.tmp", book_path);
    }
    if (n <= 0 || (size_t)n >= sizeof(temp_path)) {
        return false;
    }
    char payload[MOS_READING_CONTEXT_BOOK_ID_MAX + 64];
    n = snprintf(payload, sizeof(payload), "{\"version\":1,\"book_id\":\"%s\"}\n", book_id);
    if (n <= 0 || (size_t)n >= sizeof(payload)) {
        return false;
    }
    struct stat st;
    if (stat(final_path, &st) == 0) {
        return false;
    }
    if (errno != ENOENT) {
        return false;
    }
    int temp_fd = open(temp_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (temp_fd < 0) return false; /* Retain an existing/recoverable temp. */
    FILE* file = fdopen(temp_fd, "wb");
    if (file == NULL) {
        close(temp_fd);
        remove(temp_path); /* This invocation exclusively created this temp. */
        return false;
    }
    bool ok = fwrite(payload, 1, (size_t)n, file) == (size_t)n;
    if (ok && fflush(file) != 0) {
        ok = false;
    }
    if (fclose(file) != 0) {
        ok = false;
    }
    if (!ok) {
        remove(temp_path);
        return false;
    }
    /* Validate the completed temp before exposing it. */
    if (stat(temp_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != (off_t)n) {
        remove(temp_path);
        return false;
    }
    FILE* verify = fopen(temp_path, "rb");
    if (verify == NULL) {
        remove(temp_path);
        return false;
    }
    char check[MOS_READING_CONTEXT_BOOK_ID_MAX + 64];
    const size_t got = fread(check, 1, sizeof(check), verify);
    const bool read_err = ferror(verify) != 0;
    fclose(verify);
    if (read_err || got != (size_t)n || memcmp(check, payload, (size_t)n) != 0) {
        remove(temp_path);
        return false;
    }
    if (stat(final_path, &st) == 0 || errno != ENOENT) {
        remove(temp_path);
        return false;
    }
    if (rename(temp_path, final_path) != 0) {
        remove(temp_path);
        return false;
    }
    return true;
}

bool mos_reading_identity_ensure(const char* book_path, mos_reading_identity_t* out) {
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (book_path == NULL || book_path[0] == '\0') {
        return false;
    }
    char sidecar[RCTX_PATH_MAX];
    if (!sidecar_path_for(book_path, sidecar, sizeof(sidecar))) {
        return false;
    }
    struct stat st;
    if (stat(sidecar, &st) == 0) {
        /* Any existing sidecar is read-only: malformed/unsupported stays untouched. */
        return read_sidecar_path(sidecar, out);
    }
    if (errno != ENOENT) {
        return false;
    }
    if (!path_in_user_books(book_path) ||
        (!ends_with_ci(book_path, ".epub") && !ends_with_ci(book_path, ".txt"))) {
        return false;
    }
    if (stat(book_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    char id[MOS_READING_CONTEXT_BOOK_ID_MAX + 1];
    if (!generate_unique_id(book_path, (int64_t)st.st_size, id, sizeof(id))) {
        return false;
    }
    if (!write_sidecar_safely(book_path, id)) {
        return false;
    }
    out->has_id = true;
    memcpy(out->book_id, id, sizeof(out->book_id));
    return true;
}
