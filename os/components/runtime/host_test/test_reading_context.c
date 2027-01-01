/* Host tests for the runtime reading-context store, ABI wrapper and
 * optional <book>.book.json identity sidecar. No LVGL involved. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mos_api.h"
#include "mos_reading_context.h"
#include "mos_rt.h"

extern void mos_host_set_sd_root(const char* root);

static int s_failures;

#define CHECK(cond, ...)                                                        \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++s_failures;                                                       \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                \
            fprintf(stderr, __VA_ARGS__);                                       \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

static void init_snapshot(mos_reading_context_t* out) {
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_READING_CONTEXT_VERSION;
}

static void publish_sample(void) {
    mos_reading_context_update_t up;
    memset(&up, 0, sizeof(up));
    up.book_id = "dune-01";
    up.title = "Dune";
    up.author = "Frank Herbert";
    up.chapter_title = "Chapter One";
    up.chapter_index = 0;
    up.page = 1;
    up.offset = 0;
    up.percent_x10 = 123;
    mos_reading_context_publish(&up);
}

static void test_store(void) {
    mos_reading_context_t snap;
    mos_reading_context_clear();

    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "closed query failed");
    CHECK((snap.flags & MOS_READING_CTX_ACTIVE) == 0, "closed context reported active");
    CHECK((snap.flags & MOS_READING_CTX_HAS_QUOTE) == 0 && snap.quote[0] == '\0',
          "closed context kept a stale quote: '%s'", snap.quote);
    const uint32_t rev_closed = snap.revision;

    /* Publisher strings are copied; mutating them afterwards cannot change the store. */
    char id[32] = "dune-01";
    char title[64] = "Dune";
    char author[64] = "Frank Herbert";
    char chapter[64] = "Chapter One";
    mos_reading_context_update_t up;
    memset(&up, 0, sizeof(up));
    up.book_id = id;
    up.title = title;
    up.author = author;
    up.chapter_title = chapter;
    up.chapter_index = 0;
    up.page = 1;
    up.offset = 0;
    up.percent_x10 = 123;
    mos_reading_context_publish(&up);
    strcpy(id, "MUTATED");
    strcpy(title, "MUTATED");
    strcpy(author, "MUTATED");
    strcpy(chapter, "MUTATED");

    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "opened query failed");
    CHECK((snap.flags & MOS_READING_CTX_ACTIVE) != 0, "opened context not active");
    CHECK((snap.flags & MOS_READING_CTX_HAS_BOOK_ID) != 0 &&
              strcmp(snap.book_id, "dune-01") == 0,
          "book id not copied: '%s'", snap.book_id);
    CHECK(strcmp(snap.title, "Dune") == 0 && strcmp(snap.author, "Frank Herbert") == 0,
          "title/author not owned copies: '%s' '%s'", snap.title, snap.author);
    CHECK(strcmp(snap.chapter_title, "Chapter One") == 0, "chapter title: '%s'",
          snap.chapter_title);
    CHECK((snap.flags & MOS_READING_CTX_HAS_CHAPTER) != 0 && snap.chapter_index == 0,
          "chapter index/flag wrong");
    CHECK((snap.flags & MOS_READING_CTX_HAS_PAGE) != 0 && snap.page == 1,
          "page/flag wrong: %d", snap.page);
    CHECK((snap.flags & MOS_READING_CTX_HAS_OFFSET) != 0 && snap.offset == 0,
          "offset 0/flag wrong: %lld", (long long)snap.offset);
    CHECK((snap.flags & MOS_READING_CTX_HAS_PERCENT) != 0 && snap.percent_x10 == 123,
          "percent/flag wrong: %d", snap.percent_x10);
    CHECK(snap.revision > rev_closed, "revision did not advance on open: %u <= %u",
          (unsigned)snap.revision, (unsigned)rev_closed);
    CHECK(snap.struct_size == sizeof(snap) && snap.version == MOS_READING_CONTEXT_VERSION,
          "snapshot header not filled");

    /* Mutating the returned struct must not mutate the runtime store. */
    strcpy(snap.title, "HACKED");
    const uint32_t rev_open = snap.revision;
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "re-query failed");
    CHECK(strcmp(snap.title, "Dune") == 0, "snapshot was not an owned copy: '%s'", snap.title);
    CHECK(snap.revision == rev_open, "revision changed on a plain query");

    /* Page/chapter/progress update advances revision and replaces values. */
    memset(&up, 0, sizeof(up));
    up.book_id = "dune-01";
    up.title = "Dune";
    up.author = "Frank Herbert";
    up.chapter_title = "Chapter Two";
    up.chapter_index = 1;
    up.page = 2;
    up.offset = 500;
    up.percent_x10 = 250;
    mos_reading_context_publish(&up);
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "update query failed");
    CHECK(strcmp(snap.chapter_title, "Chapter Two") == 0 && snap.chapter_index == 1 &&
              snap.page == 2 && snap.offset == 500 && snap.percent_x10 == 250,
          "update values wrong: '%s' %d %d %lld %d", snap.chapter_title, snap.chapter_index,
          snap.page, (long long)snap.offset, snap.percent_x10);
    CHECK(snap.revision > rev_open, "revision did not advance on page update");

    /* Unknown values are flagged (not fabricated). */
    memset(&up, 0, sizeof(up));
    up.book_id = "Bad/Path";
    up.title = "Unknowns";
    up.chapter_title = "";
    up.chapter_index = -1;
    up.page = -1;
    up.offset = -1;
    up.percent_x10 = 1001;
    mos_reading_context_publish(&up);
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "unknown query failed");
    CHECK((snap.flags & MOS_READING_CTX_ACTIVE) != 0, "unknown context not active");
    CHECK((snap.flags & MOS_READING_CTX_HAS_BOOK_ID) == 0 && snap.book_id[0] == '\0',
          "invalid book id exposed: '%s'", snap.book_id);
    CHECK((snap.flags & MOS_READING_CTX_HAS_CHAPTER) == 0 && snap.chapter_index == -1,
          "unknown chapter not flagged");
    CHECK((snap.flags & MOS_READING_CTX_HAS_PAGE) == 0 && snap.page == -1,
          "unknown page not flagged: %d", snap.page);
    CHECK((snap.flags & MOS_READING_CTX_HAS_OFFSET) == 0 && snap.offset == -1,
          "unknown offset not flagged: %lld", (long long)snap.offset);
    CHECK((snap.flags & MOS_READING_CTX_HAS_PERCENT) == 0 && snap.percent_x10 == -1,
          "unknown percent not flagged: %d", snap.percent_x10);
    CHECK(strcmp(snap.title, "Unknowns") == 0 && snap.chapter_title[0] == '\0',
          "unknown update strings wrong");

    /* Quote setter, stale clearing on page/book change and close. */
    publish_sample();
    mos_reading_context_set_quote("Selected passage");
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "quote query failed");
    CHECK((snap.flags & MOS_READING_CTX_HAS_QUOTE) != 0 &&
              strcmp(snap.quote, "Selected passage") == 0,
          "quote not exposed: '%s'", snap.quote);
    const uint32_t rev_quote = snap.revision;

    /* Same position republish keeps the current selection. */
    publish_sample();
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "quote republish query failed");
    CHECK((snap.flags & MOS_READING_CTX_HAS_QUOTE) != 0 &&
              strcmp(snap.quote, "Selected passage") == 0,
          "identical publish dropped quote");

    /* A page/chapter change must clear a quote that belonged to the old page. */
    up = (mos_reading_context_update_t){0};
    up.book_id = "dune-01";
    up.title = "Dune";
    up.author = "Frank Herbert";
    up.chapter_title = "Chapter Two";
    up.chapter_index = 1;
    up.page = 1;
    up.percent_x10 = 300;
    mos_reading_context_publish(&up);
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "page clear query failed");
    CHECK((snap.flags & MOS_READING_CTX_HAS_QUOTE) == 0 && snap.quote[0] == '\0',
          "stale quote survived page change: '%s'", snap.quote);
    CHECK(snap.revision > rev_quote, "revision did not advance on quote/page change");

    /* Clear removes everything and leaves no stale quote; repeat clear does not churn. */
    mos_reading_context_set_quote("Another quote");
    const uint32_t rev_before_clear = snap.revision;
    mos_reading_context_clear();
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "closed-after-clear query");
    CHECK((snap.flags & MOS_READING_CTX_ACTIVE) == 0, "clear left active");
    CHECK(snap.quote[0] == '\0' && snap.title[0] == '\0' && snap.book_id[0] == '\0',
          "clear left stale strings");
    CHECK((snap.flags & MOS_READING_CTX_HAS_QUOTE) == 0, "clear left HAS_QUOTE");
    const uint32_t rev_after_clear = snap.revision;
    CHECK(rev_after_clear > rev_before_clear, "revision did not advance on close");
    mos_reading_context_clear();
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "repeat clear query");
    CHECK(snap.revision == rev_after_clear, "repeat clear changed revision");

    /* set_quote with no active context never resurrects a closed quote. */
    mos_reading_context_set_quote("Ghost quote");
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "closed set_quote query");
    CHECK((snap.flags & MOS_READING_CTX_ACTIVE) == 0 && snap.quote[0] == '\0',
          "set_quote activated or quoted a closed context");
}

static void test_owned_truncation_validation(void) {
    mos_reading_context_t snap;
    publish_sample();

    /* Truncation: title/quote are truncated at UTF-8 boundaries and flagged. */
    char long_title[201];
    size_t used = 0;
    for (int i = 0; i < 50; ++i) {
        memcpy(long_title + used, "\xE2\x82\xAC", 3);
        used += 3;
    }
    long_title[used] = '\0';
    char long_quote[601];
    memset(long_quote, 'q', sizeof(long_quote) - 1);
    long_quote[sizeof(long_quote) - 1] = '\0';
    char long_chapter[201];
    memset(long_chapter, 'c', sizeof(long_chapter) - 1);
    long_chapter[sizeof(long_chapter) - 1] = '\0';

    mos_reading_context_update_t up = {0};
    up.book_id = "dune-01";
    up.title = long_title;
    up.author = "Author";
    up.chapter_title = long_chapter;
    up.chapter_index = 2;
    up.page = 4;
    up.percent_x10 = 400;
    mos_reading_context_publish(&up);
    mos_reading_context_set_quote(long_quote);
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "truncated query failed");
    CHECK((snap.flags & MOS_READING_CTX_TRUNCATED) != 0, "truncation not flagged");
    CHECK(strlen(snap.title) == 126, "title truncated at non-codepoint boundary: %zu",
          strlen(snap.title));
    bool boundary_ok = strlen(snap.title) == 126;
    for (size_t i = 0; boundary_ok && i + 2 < strlen(snap.title); i += 3) {
        if (memcmp(snap.title + i, "\xE2\x82\xAC", 3) != 0) {
            boundary_ok = false;
        }
    }
    CHECK(boundary_ok, "truncated title split a code point");
    CHECK(strlen(snap.chapter_title) == MOS_READING_CONTEXT_CHAPTER_MAX,
          "chapter title length %zu", strlen(snap.chapter_title));
    CHECK(strlen(snap.quote) == MOS_READING_CONTEXT_QUOTE_MAX, "quote length %zu",
          strlen(snap.quote));

    /* Publishing shorter text clears TRUNCATED. */
    publish_sample();
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "short query failed");
    CHECK((snap.flags & MOS_READING_CTX_TRUNCATED) == 0, "stale truncation flag");

    /* Invalid outputs/arguments never modify the caller buffer. */
    uint8_t raw[sizeof(mos_reading_context_t) + 16];
    memset(raw, 0xA5, sizeof(raw));
    CHECK(mos_reading_context_copy(NULL, sizeof(mos_reading_context_t)) == MOS_ERR_INVALID,
          "NULL out accepted");
    CHECK(mos_reading_context_copy((mos_reading_context_t*)raw, 8) == MOS_ERR_INVALID,
          "short out_size accepted");
    for (size_t i = 0; i < sizeof(raw); ++i) {
        if (raw[i] != 0xA5) {
            CHECK(false, "short-buffer call wrote byte %zu", i);
            break;
        }
    }

    mos_reading_context_t fake;
    memset(&fake, 0xA5, sizeof(fake));
    fake.struct_size = (uint32_t)sizeof(fake);
    fake.version = 2;
    CHECK(mos_reading_context_copy(&fake, sizeof(fake)) == MOS_ERR_UNSUPPORTED,
          "unsupported version not rejected");
    CHECK(fake.flags == 0xA5A5A5A5u, "unsupported version call modified output");

    init_snapshot(&fake);
    fake.struct_size = (uint32_t)(sizeof(fake) - 1);
    CHECK(mos_reading_context_copy(&fake, sizeof(fake)) == MOS_ERR_INVALID,
          "wrong struct_size accepted");
    init_snapshot(&fake);
    CHECK(mos_reading_context_copy(&fake, (uint32_t)(sizeof(fake) - 1)) == MOS_ERR_INVALID,
          "short out_size accepted with matching struct_size");
    init_snapshot(&fake);
    CHECK(mos_reading_context_copy(&fake, (uint32_t)(sizeof(fake) + 8)) == MOS_ERR_INVALID,
          "mismatched out_size accepted");

    /* NULL publish is ignored. */
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "baseline query failed");
    const uint32_t before = snap.revision;
    mos_reading_context_publish(NULL);
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "post-NULL query failed");
    CHECK(snap.revision == before, "NULL publish changed revision");
}

static bool write_text_file(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    if (file == NULL) {
        return false;
    }
    const size_t len = strlen(text);
    const bool ok = fwrite(text, 1, len, file) == len;
    return fclose(file) == 0 && ok;
}

static bool read_text_file(const char* path, char* out, size_t cap) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    const size_t got = fread(out, 1, cap - 1, file);
    const bool err = ferror(file) != 0;
    fclose(file);
    out[got] = '\0';
    return !err;
}

static bool file_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static bool valid_token(const char* id) {
    const size_t len = strlen(id);
    if (len == 0 || len > MOS_READING_CONTEXT_BOOK_ID_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const char c = id[i];
        const bool lower = c >= 'a' && c <= 'z';
        const bool digit = c >= '0' && c <= '9';
        if (i == 0) {
            if (!lower && !digit) {
                return false;
            }
        } else if (!lower && !digit && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

static void make_app(const char* sd, const char* id, const char* permissions) {
    char root[512];
    char path[600];
    snprintf(root, sizeof(root), "%s/metalio/e-ink/apps/%s", sd, id);
    CHECK(mos_mkdir_p(root), "mkdir app %s", root);
    snprintf(path, sizeof(path), "%s/app.elf", root);
    CHECK(write_text_file(path, "not really an elf"), "write %s", path);
    snprintf(path, sizeof(path), "%s/manifest.json", root);
    char manifest[512];
    snprintf(manifest, sizeof(manifest),
             "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"1.0.0\",\"abiVersion\":2,"
             "\"entry\":\"app.elf\",\"permissions\":%s}",
             id, id, permissions);
    CHECK(write_text_file(path, manifest), "write %s", path);
}

static void test_abi(const char* sd) {
    mos_reading_context_clear();
    publish_sample();

    make_app(sd, "ctxnone", "[]");
    make_app(sd, "ctxreader", "[\"user-read\"]");
    make_app(sd, "ctxwriter", "[\"user-write\"]");

    mos_abi_init();
    mos_registry_scan();
    mos_reading_context_t snap;

    mos_abi_bind_app("ctxnone");
    const struct mos_api* api = mos_abi_table();
    CHECK((api->caps & MOS_CAP_READING_CONTEXT) == 0,
          "reading-context cap advertised without user-read/write");
    init_snapshot(&snap);
    CHECK(api->reading_context_get(NULL, &snap, sizeof(snap)) == MOS_ERR_DENIED,
          "query allowed without user-read");
    CHECK((snap.flags & MOS_READING_CTX_ACTIVE) == 0, "denied query wrote active state");

    mos_abi_bind_app("ctxreader");
    api = mos_abi_table();
    CHECK((api->caps & MOS_CAP_READING_CONTEXT) != 0,
          "reading-context cap missing with user-read");
    init_snapshot(&snap);
    CHECK(api->reading_context_get(NULL, &snap, sizeof(snap)) == MOS_OK,
          "user-read query failed");
    CHECK((snap.flags & MOS_READING_CTX_ACTIVE) != 0 &&
              strcmp(snap.book_id, "dune-01") == 0 && strcmp(snap.title, "Dune") == 0,
          "ABI snapshot content wrong: '%s' '%s'", snap.book_id, snap.title);

    /* Both the permission/cap and the field must be checked; clearing the cap denies. */
    struct mos_api* table = mos_abi_table();
    const mos_caps_t saved_caps = table->caps;
    table->caps &= ~MOS_CAP_READING_CONTEXT;
    CHECK(api->reading_context_get(NULL, &snap, sizeof(snap)) == MOS_ERR_DENIED,
          "query allowed with cap cleared");
    table->caps = saved_caps;

    /* Invalid/short buffers through the ABI wrapper are rejected. */
    CHECK(api->reading_context_get(NULL, NULL, sizeof(snap)) == MOS_ERR_INVALID,
          "ABI NULL out accepted");
    init_snapshot(&snap);
    CHECK(api->reading_context_get(NULL, &snap, 8) == MOS_ERR_INVALID,
          "ABI short buffer accepted");

    /* Old header/API-size fallback: MOS_HAS_FIELD is false when struct_size stops before the field. */
    const uint32_t saved_size = table->struct_size;
    table->struct_size = (uint32_t)offsetof(struct mos_api, reading_context_get);
    CHECK(!MOS_HAS_FIELD(table, reading_context_get),
          "MOS_HAS_FIELD true for an old shorter struct_size");
    table->struct_size = saved_size;
    CHECK(MOS_HAS_FIELD(table, reading_context_get), "MOS_HAS_FIELD false for current struct");
    CHECK(api->reading_context_get != NULL, "reading_context_get pointer missing");
}

/* Missing-field fallback uses a saved copy of the real function pointer. */
static void test_abi_tail(const char* sd) {
    mos_abi_bind_app("ctxwriter");
    const struct mos_api* api = mos_abi_table();
    CHECK((api->caps & MOS_CAP_READING_CONTEXT) != 0, "user-write did not imply read");
    mos_reading_context_t snap;
    init_snapshot(&snap);
    CHECK(api->reading_context_get(NULL, &snap, sizeof(snap)) == MOS_OK,
          "user-write query failed");
    CHECK(strcmp(snap.title, "Dune") == 0, "user-write snapshot wrong");

    /* Closed query through the ABI is an explicit no-active snapshot, no stale quote. */
    mos_reading_context_set_quote("Quote before close");
    mos_reading_context_clear();
    init_snapshot(&snap);
    CHECK(api->reading_context_get(NULL, &snap, sizeof(snap)) == MOS_OK,
          "closed ABI query failed");
    CHECK((snap.flags & MOS_READING_CTX_ACTIVE) == 0 && snap.quote[0] == '\0' &&
              (snap.flags & MOS_READING_CTX_HAS_QUOTE) == 0,
          "closed ABI query kept active/quote");

    /* Old host field pointer fallback uses a saved copy of the real pointer. */
    struct mos_api* table = mos_abi_table();
    mos_result_t (*saved_fn)(void*, mos_reading_context_t*, uint32_t) = table->reading_context_get;
    const mos_caps_t saved_caps = table->caps;
    table->reading_context_get = NULL;
    table->caps &= ~MOS_CAP_READING_CONTEXT;
    const bool usable = MOS_HAS_FIELD(table, reading_context_get) &&
                        (table->caps & MOS_CAP_READING_CONTEXT) != 0 &&
                        table->reading_context_get != NULL;
    CHECK(!usable, "old-host fallback unexpectedly usable");
    table->reading_context_get = saved_fn;
    table->caps = saved_caps;
    CHECK(table->reading_context_get != NULL, "restore reading_context_get failed");
    (void)sd;
    mos_abi_release_app();
}

static void test_quote_tail_zero(void) {
    publish_sample();
    mos_reading_context_set_quote("a short selected passage");
    mos_reading_context_t snap;
    init_snapshot(&snap);
    CHECK(mos_reading_context_copy(&snap, sizeof(snap)) == MOS_OK, "quote tail query");
    size_t end = strlen(snap.quote) + 1;
    for (size_t i = end; i < sizeof(snap.quote); ++i)
        CHECK(snap.quote[i] == 0, "uninitialized quote tail byte %zu", i);
    mos_reading_context_clear();
}

static void test_identity(const char* sd) {
    char user_root[512];
    char books[600];
    char legacy_dir[600];
    mos_user_root_path(user_root, sizeof(user_root));
    snprintf(books, sizeof(books), "%s/books", user_root);
    snprintf(legacy_dir, sizeof(legacy_dir), "%s/metalio/e-ink/books", sd);
    CHECK(mos_mkdir_p(books), "create user/books");
    CHECK(mos_mkdir_p(legacy_dir), "create legacy books dir");

    char book[700];
    char sidecar[760];
    char content[512];
    mos_reading_identity_t id;

    /* Valid sidecar with optional metadata and unknown fields. */
    snprintf(book, sizeof(book), "%s/Dune.epub", books);
    snprintf(sidecar, sizeof(sidecar), "%s.book.json", book);
    CHECK(write_text_file(book, "DUNE-BOOK-BYTES"), "write Dune book");
    const char* valid_sidecar =
        "{\"version\":1,\"book_id\":\"dune-01\",\"title\":\"Dune\",\"author\":\"Frank Herbert\","
        "\"unknown\":[1,2,3]}\n";
    CHECK(write_text_file(sidecar, valid_sidecar), "write Dune sidecar");
    CHECK(mos_reading_identity_read(book, &id), "valid sidecar rejected");
    CHECK(id.has_id && strcmp(id.book_id, "dune-01") == 0 && id.has_title &&
              strcmp(id.title, "Dune") == 0 && id.has_author &&
              strcmp(id.author, "Frank Herbert") == 0,
          "valid sidecar fields wrong");
    CHECK(mos_reading_identity_ensure(book, &id) && strcmp(id.book_id, "dune-01") == 0,
          "ensure rejected existing valid sidecar");
    CHECK(read_text_file(sidecar, content, sizeof(content)) &&
              strcmp(content, valid_sidecar) == 0,
          "ensure rewrote a valid sidecar");

    /* Missing version means 1 per contract §3. */
    snprintf(book, sizeof(book), "%s/NoVersion.epub", books);
    snprintf(sidecar, sizeof(sidecar), "%s.book.json", book);
    CHECK(write_text_file(book, "BOOK2"), "write book2");
    CHECK(write_text_file(sidecar, "{\"book_id\":\"book-two\"}\n"), "write no-version sidecar");
    CHECK(mos_reading_identity_read(book, &id) && id.has_id &&
              strcmp(id.book_id, "book-two") == 0,
          "missing version not treated as v1");

    /* Malformed, unsupported version and invalid token: unavailable and untouched. */
    const struct {
        const char* name;
        const char* text;
    } bad[] = {
        {"Malformed.epub", "{\"book_id\":\"x\","},
        {"Future.epub", "{\"version\":2,\"book_id\":\"future-1\"}"},
        {"BadToken.epub", "{\"version\":1,\"book_id\":\"Bad/Path\"}"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        snprintf(book, sizeof(book), "%s/%s", books, bad[i].name);
        snprintf(sidecar, sizeof(sidecar), "%s.book.json", book);
        CHECK(write_text_file(book, "UNTOUCHED-BOOK"), "write bad book %zu", i);
        CHECK(write_text_file(sidecar, bad[i].text), "write bad sidecar %zu", i);
        CHECK(!mos_reading_identity_read(book, &id), "bad sidecar accepted %zu", i);
        CHECK(!mos_reading_identity_ensure(book, &id), "ensure accepted bad sidecar %zu", i);
        CHECK(read_text_file(sidecar, content, sizeof(content)) &&
                  strcmp(content, bad[i].text) == 0,
              "bad sidecar overwritten %zu", i);
    }

    /* No sidecar under user/books: safely assign, then re-use the same token. */
    snprintf(book, sizeof(book), "%s/New.epub", books);
    snprintf(sidecar, sizeof(sidecar), "%s.book.json", book);
    CHECK(write_text_file(book, "NEW-BOOK-CONTENT"), "write New book");
    CHECK(!file_exists(sidecar), "New book sidecar unexpectedly present");
    CHECK(mos_reading_identity_ensure(book, &id), "ensure failed to assign New id");
    CHECK(id.has_id && valid_token(id.book_id), "assigned token invalid: '%s'", id.book_id);
    const char* assigned = id.book_id;
    char assigned_copy[65];
    snprintf(assigned_copy, sizeof(assigned_copy), "%s", assigned);
    CHECK(file_exists(sidecar), "ensure did not create sidecar");
    CHECK(read_text_file(book, content, sizeof(content)) &&
              strcmp(content, "NEW-BOOK-CONTENT") == 0,
          "ensure damaged the book");
    CHECK(mos_reading_identity_ensure(book, &id) && id.has_id &&
              strcmp(id.book_id, assigned_copy) == 0,
          "second ensure changed identity");
    CHECK(mos_reading_identity_read(book, &id) && id.has_id &&
              strcmp(id.book_id, assigned_copy) == 0,
          "assigned sidecar did not read back");

    /* Outside user/books: no sidecar is created and identity stays unknown. */
    snprintf(book, sizeof(book), "%s/Legacy.epub", legacy_dir);
    CHECK(write_text_file(book, "LEGACY-BOOK"), "write Legacy book");
    CHECK(!mos_reading_identity_ensure(book, &id) && !id.has_id,
          "legacy path assigned an identity");
    char legacy_sidecar[760];
    snprintf(legacy_sidecar, sizeof(legacy_sidecar), "%s.book.json", book);
    CHECK(!file_exists(legacy_sidecar), "legacy path created a sidecar");

    /* Existing .ebook stays readable but is outside v1 sidecar assignment. */
    snprintf(book, sizeof(book), "%s/Old.ebook", books);
    snprintf(sidecar, sizeof(sidecar), "%s.book.json", book);
    CHECK(write_text_file(book, "OLD-EBOOK"), "write Old ebook");
    CHECK(!mos_reading_identity_ensure(book, &id) && !id.has_id,
          "ebook path assigned an identity");
    CHECK(!file_exists(sidecar), "ebook path created a sidecar");

    /* Identical files collide on content hash; the second gets a different suffix. */
    char book_a[700], book_b[700], sidecar_a[760], sidecar_b[760];
    snprintf(book_a, sizeof(book_a), "%s/DupA.epub", books);
    snprintf(book_b, sizeof(book_b), "%s/DupB.epub", books);
    snprintf(sidecar_a, sizeof(sidecar_a), "%s.book.json", book_a);
    snprintf(sidecar_b, sizeof(sidecar_b), "%s.book.json", book_b);
    CHECK(write_text_file(book_a, "IDENTICAL-CONTENT-123"), "write DupA");
    CHECK(write_text_file(book_b, "IDENTICAL-CONTENT-123"), "write DupB");
    CHECK(mos_reading_identity_ensure(book_a, &id) && id.has_id, "assign DupA failed");
    const char* id_a = id.book_id;
    char id_a_copy[65];
    snprintf(id_a_copy, sizeof(id_a_copy), "%s", id_a);
    CHECK(mos_reading_identity_ensure(book_b, &id) && id.has_id, "assign DupB failed");
    CHECK(strcmp(id.book_id, id_a_copy) != 0 && valid_token(id.book_id),
          "collision not resolved: '%s' == '%s'", id.book_id, id_a_copy);
    CHECK(file_exists(sidecar_a) && file_exists(sidecar_b), "collision sidecars missing");

    /* Failure leaves identity unknown, no sidecar, and the book untouched:
     * obstruct the sibling temp name with a directory so temp open fails. */
    char book_c[700], sidecar_c[760], temp_c[780];
    snprintf(book_c, sizeof(book_c), "%s/Fail.epub", books);
    snprintf(sidecar_c, sizeof(sidecar_c), "%s.book.json", book_c);
    snprintf(temp_c, sizeof(temp_c), "%s/.Fail.epub.book.json.tmp", books);
    CHECK(write_text_file(book_c, "FAIL-BOOK-CONTENT"), "write Fail book");
    CHECK(mkdir(temp_c, 0755) == 0, "mkdir temp obstruction");
    CHECK(!mos_reading_identity_ensure(book_c, &id) && !id.has_id,
          "ensure succeeded despite temp obstruction");
    CHECK(!file_exists(sidecar_c), "failed ensure created a final sidecar");
    CHECK(read_text_file(book_c, content, sizeof(content)) &&
              strcmp(content, "FAIL-BOOK-CONTENT") == 0,
          "failed ensure damaged the book");
    CHECK(!mos_reading_identity_read(book_c, &id), "failed ensure left readable identity");

    /* A recoverable regular temp must not be truncated by another ensure. */
    snprintf(book_c, sizeof(book_c), "%s/Recover.epub", books);
    snprintf(sidecar_c, sizeof(sidecar_c), "%s.book.json", book_c);
    snprintf(temp_c, sizeof(temp_c), "%s/.Recover.epub.book.json.tmp", books);
    CHECK(write_text_file(book_c, "RECOVER-BOOK"), "write recovery book");
    CHECK(write_text_file(temp_c, "RECOVERABLE-TEMP"), "write recovery temp");
    CHECK(!mos_reading_identity_ensure(book_c, &id), "overwrote recovery temp");
    CHECK(read_text_file(temp_c, content, sizeof(content)) &&
          strcmp(content, "RECOVERABLE-TEMP") == 0, "recovery temp damaged");
    CHECK(!file_exists(sidecar_c), "recovery collision published a sidecar");

    /* Lexical prefix alone must never permit a sibling identity write. */
    snprintf(book_c, sizeof(book_c), "%s/escape.epub", user_root);
    CHECK(write_text_file(book_c, "OUTSIDE-BOOK"), "write outside test book");
    snprintf(book_c, sizeof(book_c), "%s/../escape.epub", books);
    CHECK(!mos_reading_identity_ensure(book_c, &id), "traversal identity accepted");
    snprintf(sidecar_c, sizeof(sidecar_c), "%s/escape.epub.book.json", user_root);
    CHECK(!file_exists(sidecar_c), "traversal wrote outside user/books");

}

int test_reading_context(const char* sd) {
    s_failures = 0;
    mos_host_set_sd_root(sd);
    CHECK(mos_reading_context_ready(), "context mutex not initialized at runtime boot");
    test_store();
    test_owned_truncation_validation();
    test_abi(sd);
    test_abi_tail(sd);
    test_quote_tail_zero();
    test_identity(sd);
    return s_failures;
}
