/* Host tests for the typed public intent runtime (P1-05): manifest handler
 * declarations, ABI validation for every action, permission scope, fixed owner
 * routing against missing/old/unrelated apps, one-in-flight BUSY, owned payload
 * lifetime, stale request IDs, close/relaunch cleanup and the native submit
 * seam. No LVGL involved. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mos_api.h"
#include "mos_intents.h"
#include "mos_manifest.h"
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

static bool write_text_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    fputs(text, f);
    return fclose(f) == 0;
}

static void apps_reset(const char* sd) {
    char root[512];
    snprintf(root, sizeof(root), "%s/metalio/e-ink/apps", sd);
    mos_rm_rf(root);
    CHECK(mos_mkdir_p(root), "create apps root");
    mos_abi_init();
}

static void make_app(const char* sd, const char* id, const char* permissions,
                     const char* intents) {
    char app_root[512];
    char path[600];
    snprintf(app_root, sizeof(app_root), "%s/metalio/e-ink/apps/%s", sd, id);
    CHECK(mos_mkdir_p(app_root), "mkdir app %s", id);
    snprintf(path, sizeof(path), "%s/app.elf", app_root);
    CHECK(write_text_file(path, "fake elf payload"), "write elf %s", id);
    char manifest[768];
    if (intents != NULL) {
        snprintf(manifest, sizeof(manifest),
                 "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"1.0.0\",\"abiVersion\":2,"
                 "\"entry\":\"app.elf\",\"permissions\":%s,\"intents\":%s}",
                 id, id, permissions, intents);
    } else {
        snprintf(manifest, sizeof(manifest),
                 "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"1.0.0\",\"abiVersion\":2,"
                 "\"entry\":\"app.elf\",\"permissions\":%s}",
                 id, id, permissions);
    }
    snprintf(path, sizeof(path), "%s/manifest.json", app_root);
    CHECK(write_text_file(path, manifest), "write manifest %s", id);
}

static void remove_app(const char* sd, const char* id) {
    char app_root[512];
    snprintf(app_root, sizeof(app_root), "%s/metalio/e-ink/apps/%s", sd, id);
    mos_rm_rf(app_root);
}

static void intent_init(mos_intent_t* intent, uint32_t action) {
    memset(intent, 0, sizeof(*intent));
    intent->struct_size = (uint32_t)sizeof(*intent);
    intent->version = MOS_INTENT_VERSION;
    intent->action = action;
    intent->chapter_index = -1;
    intent->page = -1;
}

static void result_init(mos_intent_result_t* out) {
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_INTENT_VERSION;
}

static void dispatch_init(mos_intent_dispatch_t* out) {
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_INTENT_DISPATCH_VERSION;
}

static void source_sample(mos_reading_context_t* src) {
    memset(src, 0, sizeof(*src));
    src->struct_size = (uint32_t)sizeof(*src);
    src->version = MOS_READING_CONTEXT_VERSION;
    src->flags = MOS_READING_CTX_ACTIVE | MOS_READING_CTX_HAS_BOOK_ID |
                 MOS_READING_CTX_HAS_CHAPTER | MOS_READING_CTX_HAS_PAGE |
                 MOS_READING_CTX_HAS_QUOTE;
    src->chapter_index = 3;
    src->page = 12;
    src->offset = -1;
    src->percent_x10 = -1;
    src->reserved = 0;
    strcpy(src->book_id, "dune-01");
    strcpy(src->title, "Dune");
    strcpy(src->author, "Frank Herbert");
    strcpy(src->chapter_title, "Chapter Three");
    strcpy(src->quote, "Selected passage");
}

static void valid_intent(mos_intent_t* intent, uint32_t action) {
    intent_init(intent, action);
    switch (action) {
        case MOS_INTENT_OPEN_DAILY_NOTE:
            strcpy(intent->date, "2024-02-29");
            break;
        case MOS_INTENT_OPEN_PATH:
        case MOS_INTENT_OPEN_FILE:
            strcpy(intent->path, "user/notes/a.md");
            break;
        case MOS_INTENT_OPEN_BOOK:
            strcpy(intent->path, "user/books/Dune.epub");
            intent->chapter_index = 3;
            strcpy(intent->quote, "Selected passage");
            break;
        case MOS_INTENT_ATTACH_VOICE_NOTE:
            intent->flags = MOS_INTENT_FLAG_HAS_SOURCE;
            source_sample(&intent->source);
            strcpy(intent->path, "user/voicenotes/20261216-093012.wav");
            break;
        case MOS_INTENT_LOOKUP_WORD:
            strcpy(intent->word, "Ephemeral");
            break;
        case MOS_INTENT_CREATE_FLASHCARD:
            intent->flags = MOS_INTENT_FLAG_HAS_SOURCE;
            source_sample(&intent->source);
            strcpy(intent->word, "Ephemeral");
            strcpy(intent->definition, "Lasting for a very short time.");
            strcpy(intent->deck, "GRE");
            break;
        case MOS_INTENT_DIAL:
        case MOS_INTENT_OPEN_SMS_THREAD:
            strcpy(intent->number, "+15551234567");
            break;
        case MOS_INTENT_EDIT_NOTE:
            strcpy(intent->path, "user/notes/sub/deep/a.md");
            break;
        case MOS_INTENT_EDIT_DAILY_NOTE:
            strcpy(intent->date, "2024-02-29");
            break;
        default:
            break;
    }
}

static mos_result_t submit_valid_cancel(const struct mos_api* api,
                                        const mos_intent_t* intent, uint32_t* id_out) {
    uint32_t id = 0;
    const mos_result_t rc = api->intent_submit(NULL, intent, (uint32_t)sizeof(*intent), &id);
    if (rc == MOS_OK) {
        if (mos_intents_finish_native(id, MOS_INTENT_OUTCOME_CANCELLED) != MOS_OK) {
            return MOS_ERR_IO;
        }
        if (id_out != NULL) *id_out = id;
    }
    return rc;
}

static void expect_invalid(const struct mos_api* api, const mos_intent_t* intent,
                           const char* what) {
    uint32_t id = 0;
    const mos_result_t rc = api->intent_submit(NULL, intent, (uint32_t)sizeof(*intent), &id);
    CHECK(rc == MOS_ERR_INVALID, "%s accepted rc=%d", what, (int)rc);
    CHECK(id == 0 && mos_intents_active_request_id() == 0,
          "%s changed request state", what);
}

static void make_route_apps(const char* sd) {
    make_app(sd, "source", "[\"user-read\",\"user-write\"]", NULL);
    make_app(sd, "plain", "[]", NULL);
    make_app(sd, "readeronly", "[\"user-read\"]", NULL);
    make_app(sd, "notes", "[\"user-read\",\"user-write\"]",
             "[\"open-daily-note\",\"open-path\",\"edit-note\",\"edit-daily-note\"]");
    make_app(sd, "voicenotes", "[\"user-read\",\"user-write\"]", "[\"attach-voice-note\"]");
    make_app(sd, "dictionary", "[\"user-read\"]", "[\"lookup-word\"]");
    make_app(sd, "flashcards", "[\"user-read\"]", "[\"create-flashcard-draft\"]");
    make_app(sd, "files", "[\"user-read\"]", "[\"open-file\"]");
    make_app(sd, "phone", "[]", "[\"dial\"]");
    make_app(sd, "messages", "[]", "[\"open-sms-thread\"]");
    /* Unrelated app declares every handler action; fixed owner routing must
     * prevent it from receiving or stealing private drafts. */
    make_app(sd, "gallery", "[\"user-read\",\"user-write\"]",
             "[\"open-daily-note\",\"open-path\",\"open-book\",\"attach-voice-note\","
             "\"lookup-word\",\"create-flashcard-draft\",\"open-file\",\"dial\","
             "\"open-sms-thread\",\"edit-note\",\"edit-daily-note\"]");
}

/* --------------------------------------------------------------- tests */

static void test_manifest_declarations(void) {
    mos_manifest_t manifest;
    char err[96];
    const char* base =
        "{\"id\":\"notes\",\"name\":\"Notes\",\"version\":\"1.0.0\",\"abiVersion\":2,"
        "\"entry\":\"app.elf\",\"permissions\":[\"user-read\",\"user-write\"],"
        "\"intents\":[\"open-daily-note\",\"open-path\",\"edit-note\","
        "\"edit-daily-note\"]}";
    CHECK(mos_manifest_parse(base, strlen(base), &manifest, err, sizeof(err)) == 0,
          "valid intent manifest rejected: %s", err);
    CHECK(manifest.intents == (mos_intents_action_bit(MOS_INTENT_OPEN_DAILY_NOTE) |
                               mos_intents_action_bit(MOS_INTENT_OPEN_PATH) |
                               mos_intents_action_bit(MOS_INTENT_EDIT_NOTE) |
                               mos_intents_action_bit(MOS_INTENT_EDIT_DAILY_NOTE)),
          "intent handler bits wrong: 0x%x", manifest.intents);

    const char* no_intents =
        "{\"id\":\"old\",\"name\":\"Old\",\"version\":\"1.0.0\",\"abiVersion\":2,"
        "\"entry\":\"app.elf\"}";
    CHECK(mos_manifest_parse(no_intents, strlen(no_intents), &manifest, err, sizeof(err)) == 0,
          "manifest without intents rejected: %s", err);
    CHECK(manifest.intents == 0, "absent intents declared handlers");

    const char* bad[] = {
        "{\"id\":\"notes\",\"name\":\"N\",\"version\":\"1.0.0\",\"abiVersion\":2,"
        "\"entry\":\"app.elf\",\"intents\":\"dial\"}",
        "{\"id\":\"notes\",\"name\":\"N\",\"version\":\"1.0.0\",\"abiVersion\":2,"
        "\"entry\":\"app.elf\",\"intents\":[\"steal-all\"]}",
        "{\"id\":\"notes\",\"name\":\"N\",\"version\":\"1.0.0\",\"abiVersion\":2,"
        "\"entry\":\"app.elf\",\"intents\":[\"\"]}",
        "{\"id\":\"notes\",\"name\":\"N\",\"version\":\"1.0.0\",\"abiVersion\":2,"
        "\"entry\":\"app.elf\",\"intents\":[\"dial\",\"dial\"]}",
        NULL,
    };
    for (int i = 0; bad[i] != NULL; ++i) {
        CHECK(mos_manifest_parse(bad[i], strlen(bad[i]), &manifest, err, sizeof(err)) != 0,
              "invalid intent declaration accepted (#%d)", i);
    }

    for (uint32_t action = MOS_INTENT_OPEN_DAILY_NOTE;
         action <= MOS_INTENT_EDIT_DAILY_NOTE; ++action) {
        const char* name = mos_intents_action_name(action);
        uint32_t parsed = 0;
        CHECK(name[0] != '\0' && mos_intents_action_from_name(name, &parsed) &&
                  parsed == action, "action name round trip %u", (unsigned)action);
        const char* owner = NULL;
        bool native = false;
        CHECK(mos_intents_fixed_owner(action, &owner, &native) && owner != NULL &&
                  owner[0] != '\0', "fixed owner missing %u", (unsigned)action);
        CHECK(mos_intents_action_bit(action) != 0, "action bit missing %u", (unsigned)action);
    }
    const char* owner = NULL;
    bool native = false;
    mos_intents_fixed_owner(MOS_INTENT_OPEN_BOOK, &owner, &native);
    CHECK(native && strcmp(owner, "reader") == 0, "open book not native reader");
    mos_intents_fixed_owner(MOS_INTENT_CREATE_FLASHCARD, &owner, &native);
    CHECK(!native && strcmp(owner, "flashcards") == 0, "flashcard owner wrong: %s", owner);
}

static void test_validation_and_abi(const char* sd) {
    mos_host_set_sd_root(sd);
    apps_reset(sd);
    make_app(sd, "source", "[\"user-read\",\"user-write\"]", NULL);
    mos_registry_scan();
    mos_abi_bind_app("source");
    const struct mos_api* api = mos_abi_table();

    CHECK(MOS_HAS_FIELD(api, intent_submit) && MOS_HAS_FIELD(api, intent_status) &&
              MOS_HAS_FIELD(api, intent_take) && MOS_HAS_FIELD(api, intent_finish),
          "intent fields absent from full table");
    CHECK(api->intent_submit != NULL && api->intent_status != NULL &&
              api->intent_take != NULL && api->intent_finish != NULL,
          "intent fields NULL");
    CHECK((api->caps & MOS_CAP_INTENTS) != 0, "MOS_CAP_INTENTS not advertised");
    CHECK((api->caps & MOS_CAP_INTENT_NOTE_HANDOFF) != 0,
          "MOS_CAP_INTENT_NOTE_HANDOFF not advertised");
    CHECK(MOS_CAP_INTENT_NOTE_HANDOFF == (mos_caps_t)(1ull << 20),
          "note-handoff cap is not the appended bit 20");
    CHECK(offsetof(struct mos_api, reading_context_get) <
              offsetof(struct mos_api, intent_submit),
          "intent fields not appended after reading_context_get");
    struct mos_api old = *api;
    old.struct_size = (uint32_t)offsetof(struct mos_api, intent_submit);
    CHECK(!MOS_HAS_FIELD(&old, intent_submit), "old table sees appended intents");
    CHECK(MOS_HAS_FIELD(&old, reading_context_get),
          "old reading_context_get offset was not preserved");

    mos_intent_result_t res;
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.state == MOS_INTENT_STATE_IDLE && res.request_id == 0 &&
              res.outcome == MOS_INTENT_OUTCOME_NONE && res.detail[0] != '\0',
          "idle status wrong");
    mos_intent_result_t bad = res;
    bad.version = 99;
    bad.request_id = 0x12345678u;
    CHECK(api->intent_status(NULL, &bad, (uint32_t)sizeof(bad)) == MOS_ERR_UNSUPPORTED &&
              bad.request_id == 0x12345678u,
          "status version error wrote output");
    result_init(&bad);
    bad.struct_size = 8;
    bad.request_id = 0x12345678u;
    CHECK(api->intent_status(NULL, &bad, (uint32_t)sizeof(bad)) == MOS_ERR_INVALID &&
              bad.request_id == 0x12345678u,
          "status size error wrote output");
    CHECK(api->intent_status(NULL, NULL, (uint32_t)sizeof(res)) == MOS_ERR_INVALID,
          "NULL status output accepted");

    /* Capability gate: clearing the cap denies all intent calls without state. */
    struct mos_api* mutable_api = mos_abi_table();
    mos_intent_t valid;
    valid_intent(&valid, MOS_INTENT_DIAL);
    uint32_t req = 0;
    mutable_api->caps &= ~(mos_caps_t)MOS_CAP_INTENTS;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &req) ==
              MOS_ERR_UNSUPPORTED,
          "cap-missing submit not UNSUPPORTED");
    CHECK(mos_intents_active_request_id() == 0, "cap-missing submit created request");
    mutable_api->caps |= MOS_CAP_INTENTS;

    /* Header/version/action validation. */
    intent_init(&valid, MOS_INTENT_DIAL);
    strcpy(valid.number, "+15551234567");
    CHECK(api->intent_submit(NULL, NULL, (uint32_t)sizeof(valid), &req) == MOS_ERR_INVALID,
          "NULL intent accepted");
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid) - 1u, &req) ==
              MOS_ERR_INVALID, "short intent size accepted");
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), NULL) == MOS_ERR_INVALID,
          "NULL request id output accepted");
    {
        mos_intent_t copy = valid;
        copy.version = 99;
        uint32_t id = 0;
        CHECK(api->intent_submit(NULL, &copy, (uint32_t)sizeof(copy), &id) ==
                  MOS_ERR_UNSUPPORTED, "wrong version not UNSUPPORTED");
    }
    {
        mos_intent_t copy = valid;
        copy.struct_size = 8;
        expect_invalid(api, &copy, "bad struct_size");
        intent_init(&copy, 99);
        uint32_t id = 0;
        CHECK(api->intent_submit(NULL, &copy, (uint32_t)sizeof(copy), &id) ==
                  MOS_ERR_UNSUPPORTED, "unknown action not UNSUPPORTED");
        intent_init(&copy, MOS_INTENT_DIAL);
        strcpy(copy.number, "+15551234567");
        copy.flags = 0x80000000u;
        expect_invalid(api, &copy, "unknown flags");
        copy.flags = 0;
        copy.reserved0 = 1;
        expect_invalid(api, &copy, "nonzero reserved");
    }

    /* Every fixed array must be NUL-terminated; no silent truncation. */
    {
        mos_intent_t damage;
        valid_intent(&damage, MOS_INTENT_OPEN_DAILY_NOTE);
        memset(damage.date, '2', sizeof(damage.date));
        expect_invalid(api, &damage, "unterminated date");
        valid_intent(&damage, MOS_INTENT_LOOKUP_WORD);
        memset(damage.word, 'w', sizeof(damage.word));
        expect_invalid(api, &damage, "unterminated word");
        valid_intent(&damage, MOS_INTENT_CREATE_FLASHCARD);
        memset(damage.definition, 'd', sizeof(damage.definition));
        expect_invalid(api, &damage, "unterminated definition");
        valid_intent(&damage, MOS_INTENT_CREATE_FLASHCARD);
        memset(damage.deck, 'k', sizeof(damage.deck));
        expect_invalid(api, &damage, "unterminated deck");
        valid_intent(&damage, MOS_INTENT_LOOKUP_WORD);
        damage.word[0] = (char)0x80;
        damage.word[1] = '\0';
        expect_invalid(api, &damage, "invalid UTF-8 word");
    }

    /* Notebook handoff flags: only the new fixed-owner edit actions accept
     * them, and CREATE_NEW is edit-note only. */
    {
        mos_intent_t t;
        valid_intent(&t, MOS_INTENT_OPEN_PATH);
        t.flags = MOS_INTENT_FLAG_CREATE_NEW;
        expect_invalid(api, &t, "create-new on old open-path");
        valid_intent(&t, MOS_INTENT_OPEN_PATH);
        t.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
        expect_invalid(api, &t, "return-to-origin on old open-path");
        valid_intent(&t, MOS_INTENT_OPEN_DAILY_NOTE);
        t.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
        expect_invalid(api, &t, "return-to-origin on old open-daily-note");
        valid_intent(&t, MOS_INTENT_EDIT_DAILY_NOTE);
        t.flags = MOS_INTENT_FLAG_CREATE_NEW;
        expect_invalid(api, &t, "create-new on edit-daily-note");
        valid_intent(&t, MOS_INTENT_EDIT_NOTE);
        t.flags = (uint32_t)0x80000000u;
        expect_invalid(api, &t, "unknown flag on edit-note");
        valid_intent(&t, MOS_INTENT_EDIT_NOTE);
        t.flags = MOS_INTENT_FLAG_CREATE_NEW | MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
        uint32_t id = 0;
        CHECK(api->intent_submit(NULL, &t, (uint32_t)sizeof(t), &id) == MOS_OK,
              "edit-note create+return rejected");
        CHECK(mos_intents_finish_native(id, MOS_INTENT_OUTCOME_CANCELLED) == MOS_OK,
              "edit-note cleanup failed");
    }

    /* edit-note paths must stay in the canonical user/notes notebook. */
    {
        const char* good[] = {"user/notes/a.md", "user/notes/sub/a.md",
                              "user/notes/deep/sub/a.md", NULL};
        for (int i = 0; good[i] != NULL; ++i) {
            mos_intent_t t;
            valid_intent(&t, MOS_INTENT_EDIT_NOTE);
            strcpy(t.path, good[i]);
            uint32_t id = 0;
            CHECK(api->intent_submit(NULL, &t, (uint32_t)sizeof(t), &id) == MOS_OK,
                  "valid edit-note path %s rejected", good[i]);
            CHECK(mos_intents_finish_native(id, MOS_INTENT_OUTCOME_CANCELLED) == MOS_OK,
                  "edit-note cleanup failed");
        }
        const char* bad[] = {"user/notes/a.txt", "user/notes/a.markdown",
                             "user/notes/.md", "user/notes/", "user/notes",
                             "user/notes//a.md", "user/other/a.md",
                             "user/notes/sub/../a.md", "user/notes/sub\\a.md",
                             "user/notes/a.md/", "sd/notes/a.md", "", NULL};
        for (int i = 0; bad[i] != NULL; ++i) {
            mos_intent_t t;
            valid_intent(&t, MOS_INTENT_EDIT_NOTE);
            strcpy(t.path, bad[i]);
            expect_invalid(api, &t, "bad edit-note path");
            valid_intent(&t, MOS_INTENT_EDIT_NOTE);
            strcpy(t.path, bad[i]);
            t.flags = MOS_INTENT_FLAG_CREATE_NEW;
            expect_invalid(api, &t, "bad create-note path");
        }
    }

    /* Per-action required-field validation. */
    const char* bad_dates[] = {"2026-02-30", "0000-01-01", "2024-13-01",
                               "2024-00-10", "2024-01-00", "2024-2-01", "", NULL};
    for (int i = 0; bad_dates[i] != NULL; ++i) {
        mos_intent_t t;
        valid_intent(&t, MOS_INTENT_OPEN_DAILY_NOTE);
        strcpy(t.date, bad_dates[i]);
        expect_invalid(api, &t, "bad date");
    }
    const char* bad_paths[] = {"sd/Books/a.epub", "user/../x", "user/notes//a.md", "user/",
                               "users/x", "music/a.md", "/user/a.md", "user/notes/a\\b",
                               "user/notes/a:b", "", NULL};
    for (int i = 0; bad_paths[i] != NULL; ++i) {
        mos_intent_t t;
        valid_intent(&t, MOS_INTENT_OPEN_PATH);
        strcpy(t.path, bad_paths[i]);
        expect_invalid(api, &t, "bad open path");
        valid_intent(&t, MOS_INTENT_OPEN_BOOK);
        strcpy(t.path, bad_paths[i]);
        expect_invalid(api, &t, "bad book path");
        valid_intent(&t, MOS_INTENT_ATTACH_VOICE_NOTE);
        strcpy(t.path, bad_paths[i]);
        expect_invalid(api, &t, "bad voice path");
        valid_intent(&t, MOS_INTENT_OPEN_FILE);
        strcpy(t.path, bad_paths[i]);
        expect_invalid(api, &t, "bad file path");
    }
    {
        mos_intent_t t;
        valid_intent(&t, MOS_INTENT_OPEN_BOOK);
        t.chapter_index = -2;
        expect_invalid(api, &t, "chapter < -1");
        valid_intent(&t, MOS_INTENT_LOOKUP_WORD);
        t.word[0] = '\0';
        expect_invalid(api, &t, "empty lookup word");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.word[0] = '\0';
        expect_invalid(api, &t, "empty flashcard word");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.definition[0] = '\0';
        expect_invalid(api, &t, "empty flashcard definition");
    }
    const char* bad_numbers[] = {"", "12", "abc", "+", "+12", "123456789012345678901",
                                 "12 34", "++123", "123-456", NULL};
    for (int i = 0; bad_numbers[i] != NULL; ++i) {
        mos_intent_t t;
        valid_intent(&t, MOS_INTENT_DIAL);
        strcpy(t.number, bad_numbers[i]);
        expect_invalid(api, &t, "bad dial number");
        valid_intent(&t, MOS_INTENT_OPEN_SMS_THREAD);
        strcpy(t.number, bad_numbers[i]);
        expect_invalid(api, &t, "bad sms number");
    }
    {
        mos_intent_t t;
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        memset(t.number, '9', sizeof(t.number));
        expect_invalid(api, &t, "unterminated number");
        /* Source context validation. */
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.source.struct_size = 8;
        expect_invalid(api, &t, "source short size");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.source.version = 99;
        {
            uint32_t id = 0;
            CHECK(api->intent_submit(NULL, &t, (uint32_t)sizeof(t), &id) ==
                      MOS_ERR_UNSUPPORTED, "source bad version not UNSUPPORTED");
        }
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.source.flags = 0x80000000u;
        expect_invalid(api, &t, "source unknown flag");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.source.book_id[0] = 'A'; /* invalid token with HAS_BOOK_ID */
        expect_invalid(api, &t, "source invalid book id");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.source.chapter_index = -1; /* HAS_CHAPTER set */
        expect_invalid(api, &t, "source chapter contradiction");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.source.page = 0; /* HAS_PAGE set */
        expect_invalid(api, &t, "source page contradiction");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.source.percent_x10 = 1001;
        expect_invalid(api, &t, "source percent range");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.source.offset = -2;
        expect_invalid(api, &t, "source offset range");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.source.quote[0] = '\0'; /* HAS_QUOTE set */
        expect_invalid(api, &t, "source empty quote");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        memset(t.source.title, 't', sizeof(t.source.title));
        expect_invalid(api, &t, "source unterminated title");
        valid_intent(&t, MOS_INTENT_CREATE_FLASHCARD);
        t.source.reserved = 1;
        expect_invalid(api, &t, "source reserved");
    }

    /* Every required action accepts a valid bounded intent and returns a new
     * owned request id; native cancel clears the one-in-flight slot. */
    uint32_t previous = 0;
    for (uint32_t action = MOS_INTENT_OPEN_DAILY_NOTE;
         action <= MOS_INTENT_EDIT_DAILY_NOTE; ++action) {
        mos_intent_t t;
        valid_intent(&t, action);
        uint32_t id = 0;
        CHECK(submit_valid_cancel(api, &t, &id) == MOS_OK && id != 0,
              "valid action %u rejected", (unsigned)action);
        CHECK(previous == 0 || id != previous, "request id reused for action %u",
              (unsigned)action);
        previous = id;
        result_init(&res);
        CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
                  res.request_id == id && res.action == action &&
                  res.state == MOS_INTENT_STATE_DONE &&
                  res.outcome == MOS_INTENT_OUTCOME_CANCELLED,
              "cancelled result wrong for action %u", (unsigned)action);
        CHECK(mos_intents_active_request_id() == 0, "active request survived cancel");
    }
    mos_abi_release_app();
}

static void test_permissions_and_routes(const char* sd) {
    apps_reset(sd);
    make_route_apps(sd);
    mos_registry_scan();
    uint32_t req = 496;
    uint32_t id = 0;
    mos_intent_t valid;
    mos_intent_result_t res;
    mos_intent_dispatch_t d;

    /* --- source permission scope --------------------------------------- */
    mos_abi_bind_app("plain");
    const struct mos_api* api = mos_abi_table();
    valid_intent(&valid, MOS_INTENT_OPEN_DAILY_NOTE);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED &&
              id == 0 && mos_intents_active_request_id() == 0,
          "no-perm daily note not denied");
    valid_intent(&valid, MOS_INTENT_OPEN_PATH);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "no-perm open path not denied");
    valid_intent(&valid, MOS_INTENT_ATTACH_VOICE_NOTE);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "no-perm attach not denied");
    valid_intent(&valid, MOS_INTENT_OPEN_BOOK);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "no-perm open book not denied");
    valid_intent(&valid, MOS_INTENT_CREATE_FLASHCARD);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "no-perm flashcard not denied");
    valid_intent(&valid, MOS_INTENT_OPEN_FILE);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "no-perm open file not denied");
    valid_intent(&valid, MOS_INTENT_EDIT_NOTE);
    valid.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "no-perm edit-note not denied");
    valid_intent(&valid, MOS_INTENT_EDIT_DAILY_NOTE);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "no-perm edit-daily-note not denied");
    valid_intent(&valid, MOS_INTENT_LOOKUP_WORD);
    CHECK(submit_valid_cancel(api, &valid, NULL) == MOS_OK,
          "no-perm lookup should be allowed");
    valid_intent(&valid, MOS_INTENT_DIAL);
    CHECK(submit_valid_cancel(api, &valid, NULL) == MOS_OK,
          "no-perm dial should be allowed");
    valid_intent(&valid, MOS_INTENT_OPEN_SMS_THREAD);
    CHECK(submit_valid_cancel(api, &valid, NULL) == MOS_OK,
          "no-perm sms should be allowed");

    mos_abi_bind_app("readeronly");
    valid_intent(&valid, MOS_INTENT_OPEN_DAILY_NOTE);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "reader-only daily note not denied");
    valid_intent(&valid, MOS_INTENT_ATTACH_VOICE_NOTE);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "reader-only attach not denied");
    valid_intent(&valid, MOS_INTENT_OPEN_PATH);
    CHECK(submit_valid_cancel(api, &valid, NULL) == MOS_OK,
          "reader-only open path rejected");
    valid_intent(&valid, MOS_INTENT_CREATE_FLASHCARD);
    CHECK(submit_valid_cancel(api, &valid, NULL) == MOS_OK,
          "reader-only flashcard rejected");
    valid_intent(&valid, MOS_INTENT_OPEN_BOOK);
    CHECK(submit_valid_cancel(api, &valid, NULL) == MOS_OK,
          "reader-only open book rejected");
    valid_intent(&valid, MOS_INTENT_EDIT_NOTE);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "reader-only edit-note not denied");
    valid_intent(&valid, MOS_INTENT_EDIT_DAILY_NOTE);
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &id) == MOS_ERR_DENIED,
          "reader-only edit-daily-note not denied");

    /* --- owned payload lifetime + fixed owner routing ------------------- */
    mos_abi_bind_app("source");
    api = mos_abi_table();
    mos_intent_t draft;
    valid_intent(&draft, MOS_INTENT_CREATE_FLASHCARD);
    char want_word[64], want_def[64], want_quote[64], want_book[64];
    strcpy(want_word, draft.word);
    strcpy(want_def, draft.definition);
    strcpy(want_quote, draft.source.quote);
    strcpy(want_book, draft.source.book_id);
    req = 0;
    CHECK(api->intent_submit(NULL, &draft, (uint32_t)sizeof(draft), &req) == MOS_OK &&
              req != 0, "flashcard submit failed");
    strcpy(draft.word, "MUTATED");
    strcpy(draft.definition, "MUTATED");
    strcpy(draft.source.quote, "MUTATED");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.request_id == req && d.dispatch && !d.native_target &&
              strcmp(d.target_id, "flashcards") == 0 &&
              strcmp(d.source_id, "source") == 0,
          "flashcard route wrong target=%s dispatch=%d", d.target_id, (int)d.dispatch);
    CHECK(strcmp(d.intent.word, want_word) == 0 &&
              strcmp(d.intent.definition, want_def) == 0 &&
              strcmp(d.intent.source.quote, want_quote) == 0 &&
              strcmp(d.intent.source.book_id, want_book) == 0,
          "owned payload was not copied before dispatch");
    strcpy(d.intent.word, "DISPATCH-MUTATED");
    strcpy(d.intent.definition, "DISPATCH-MUTATED");
    /* A second dispatch must not hand out the in-ROUTING request again. */
    mos_intent_dispatch_t again;
    dispatch_init(&again);
    CHECK(mos_intents_dispatch(&again, (uint32_t)sizeof(again), false) == MOS_OK &&
              again.request_id == 0, "request dispatched twice");
    mos_intents_route_ack(req, true);

    /* Unrelated app cannot take/finish; correct handler can. */
    mos_abi_bind_app("gallery");
    api = mos_abi_table();
    mos_intent_t taken;
    memset(&taken, 0, sizeof(taken));
    taken.struct_size = (uint32_t)sizeof(taken);
    taken.version = MOS_INTENT_VERSION;
    CHECK(api->intent_take(NULL, req, &taken, (uint32_t)sizeof(taken)) == MOS_ERR_DENIED,
          "unrelated app took draft");
    CHECK(api->intent_finish(NULL, req, MOS_INTENT_OUTCOME_OK) == MOS_ERR_DENIED,
          "unrelated app finished request");

    mos_abi_bind_app("flashcards");
    api = mos_abi_table();
    mos_intent_t sentinel;
    memset(&sentinel, 0, sizeof(sentinel));
    sentinel.struct_size = (uint32_t)sizeof(sentinel);
    sentinel.version = 99;
    sentinel.definition[0] = 'Z';
    CHECK(api->intent_take(NULL, req, &sentinel, (uint32_t)sizeof(sentinel)) ==
              MOS_ERR_UNSUPPORTED && sentinel.definition[0] == 'Z',
          "take header validation failed");
    CHECK(api->intent_take(NULL, req + 1, &taken, (uint32_t)sizeof(taken)) ==
              MOS_ERR_INVALID, "stale take id accepted");
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.state == MOS_INTENT_STATE_PENDING,
          "handler status pending wrong");
    CHECK(api->intent_take(NULL, req, &taken, (uint32_t)sizeof(taken)) == MOS_OK &&
              taken.action == MOS_INTENT_CREATE_FLASHCARD &&
              strcmp(taken.word, want_word) == 0 &&
              strcmp(taken.definition, want_def) == 0 &&
              strcmp(taken.source.quote, want_quote) == 0 &&
              strcmp(taken.source.book_id, want_book) == 0,
          "handler payload not owned/original");
    taken.word[0] = 'X';
    CHECK(api->intent_take(NULL, req, &taken, (uint32_t)sizeof(taken)) == MOS_OK &&
              strcmp(taken.word, want_word) == 0,
          "returned payload was not an owned copy");
    CHECK(api->intent_finish(NULL, req, MOS_INTENT_OUTCOME_NONE) == MOS_ERR_INVALID,
          "non-terminal outcome accepted");
    CHECK(api->intent_finish(NULL, req, MOS_INTENT_OUTCOME_OK) == MOS_OK,
          "handler finish failed");
    CHECK(mos_intents_active_request_id() == 0, "request stayed active after finish");
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.action == MOS_INTENT_CREATE_FLASHCARD &&
              res.state == MOS_INTENT_STATE_DONE && res.outcome == MOS_INTENT_OUTCOME_OK,
          "handler result wrong");
    mos_abi_bind_app("source");
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.outcome == MOS_INTENT_OUTCOME_OK,
          "source result wrong");
    mos_abi_bind_app("gallery");
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_ERR_DENIED,
          "unrelated app read status");

    /* Stale request id cannot complete a newer request. */
    mos_abi_bind_app("source");
    api = mos_abi_table();
    uint32_t old_id = req;
    valid_intent(&valid, MOS_INTENT_DIAL);
    req = 0;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &req) == MOS_OK &&
              req != 0 && req != old_id, "new dial submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.dispatch && d.request_id == req && strcmp(d.target_id, "phone") == 0,
          "dial route wrong");
    mos_intents_route_ack(req, true);
    mos_abi_bind_app("phone");
    api = mos_abi_table();
    CHECK(api->intent_finish(NULL, old_id, MOS_INTENT_OUTCOME_OK) == MOS_ERR_INVALID,
          "stale id finished active request");
    CHECK(mos_intents_active_request_id() == req, "stale finish changed active");
    CHECK(api->intent_finish(NULL, req, MOS_INTENT_OUTCOME_OK) == MOS_OK,
          "dial handler finish failed");
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.outcome == MOS_INTENT_OUTCOME_OK,
          "dial result wrong");

    /* --- missing app, old app/no declaration, unrelated declaration ----- */
    remove_app(sd, "flashcards");
    mos_registry_scan();
    mos_abi_bind_app("source");
    api = mos_abi_table();
    valid_intent(&valid, MOS_INTENT_CREATE_FLASHCARD);
    req = 0;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &req) == MOS_OK,
          "missing-handler submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.request_id == req && !d.dispatch &&
              d.outcome == MOS_INTENT_OUTCOME_UNAVAILABLE &&
              strcmp(d.target_id, "flashcards") == 0,
          "missing handler gave outcome %u target=%s", (unsigned)d.outcome, d.target_id);
    CHECK(mos_intents_active_request_id() == 0, "missing handler left active request");
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.state == MOS_INTENT_STATE_DONE &&
              res.outcome == MOS_INTENT_OUTCOME_UNAVAILABLE && res.detail[0] != '\0',
          "missing handler status wrong");
    CHECK(strcmp(mos_intents_fallback_text(MOS_INTENT_CREATE_FLASHCARD,
                                           MOS_INTENT_OUTCOME_UNAVAILABLE),
                 "Flashcards is not installed") == 0,
          "flashcard fallback text wrong");
    CHECK(mos_intents_active_request_id() == 0, "missing handler orphan");

    /* Old app without handler declaration. */
    remove_app(sd, "files");
    make_app(sd, "files", "[\"user-read\"]", NULL);
    mos_registry_scan();
    mos_abi_bind_app("source");
    api = mos_abi_table();
    valid_intent(&valid, MOS_INTENT_OPEN_FILE);
    req = 0;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &req) == MOS_OK,
          "old-app submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              !d.dispatch && d.outcome == MOS_INTENT_OUTCOME_UNAVAILABLE &&
              d.request_id == req, "old app without declaration accepted");
    /* Missing app entirely. */
    remove_app(sd, "files");
    mos_registry_scan();
    mos_abi_bind_app("source");
    api = mos_abi_table();
    req = 0;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &req) == MOS_OK,
          "missing files submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              !d.dispatch && d.outcome == MOS_INTENT_OUTCOME_UNAVAILABLE &&
              d.request_id == req, "missing files handler accepted");

    /* Handler permission denial: Notes declares open-daily-note/edit-note but
     * lacks user-write. */
    remove_app(sd, "notes");
    make_app(sd, "notes", "[\"user-read\"]", "[\"open-daily-note\",\"edit-note\"]");
    mos_registry_scan();
    mos_abi_bind_app("source");
    api = mos_abi_table();
    valid_intent(&valid, MOS_INTENT_OPEN_DAILY_NOTE);
    req = 0;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &req) == MOS_OK,
          "handler-permission submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              !d.dispatch && d.outcome == MOS_INTENT_OUTCOME_DENIED &&
              d.request_id == req && strcmp(d.target_id, "notes") == 0,
          "handler permission denial wrong: outcome=%u", (unsigned)d.outcome);
    CHECK(mos_intents_active_request_id() == 0, "denied handler left active request");

    valid_intent(&valid, MOS_INTENT_EDIT_NOTE);
    valid.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
    req = 0;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &req) == MOS_OK,
          "handler-permission edit submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              !d.dispatch && d.outcome == MOS_INTENT_OUTCOME_DENIED &&
              d.request_id == req && strcmp(d.target_id, "notes") == 0,
          "edit-note handler permission denial wrong: outcome=%u",
          (unsigned)d.outcome);
    CHECK(mos_intents_active_request_id() == 0, "denied edit handler left active");

    /* Old Notes package: still declares open-path/open-daily-note but not the
     * new edit actions, so the handoff must not be routed to an old handler. */
    remove_app(sd, "notes");
    make_app(sd, "notes", "[\"user-read\",\"user-write\"]",
             "[\"open-daily-note\",\"open-path\"]");
    mos_registry_scan();
    mos_abi_bind_app("source");
    api = mos_abi_table();
    valid_intent(&valid, MOS_INTENT_EDIT_DAILY_NOTE);
    valid.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
    req = 0;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &req) == MOS_OK,
          "old-notes edit submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              !d.dispatch && d.outcome == MOS_INTENT_OUTCOME_UNAVAILABLE &&
              d.request_id == req && strcmp(d.target_id, "notes") == 0,
          "old Notes package accepted edit handoff: outcome=%u", (unsigned)d.outcome);
    CHECK(mos_intents_active_request_id() == 0, "old Notes handoff left active");

    /* --- busy/call overlay combats one-in-flight ------------------------ */
    remove_app(sd, "notes");
    mos_registry_scan();
    mos_abi_bind_app("source");
    api = mos_abi_table();
    valid_intent(&valid, MOS_INTENT_DIAL); /* phone app is installed */
    /* phone still installed unless removed; not removed above. */
    req = 0;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &req) == MOS_OK,
          "busy baseline submit failed");
    uint32_t other = 0;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &other) ==
              MOS_ERR_BUSY, "second in-flight submit not BUSY");
    CHECK(mos_intents_active_request_id() == req, "BUSY changed active request");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), true) == MOS_OK &&
              d.request_id == req && !d.dispatch &&
              d.outcome == MOS_INTENT_OUTCOME_BUSY,
          "call/busy dispatch outcome wrong");
    CHECK(mos_intents_active_request_id() == 0, "BUSY left active request");
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.outcome == MOS_INTENT_OUTCOME_BUSY && res.request_id == req,
          "BUSY result wrong");
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &other) == MOS_OK &&
              other != req, "source lost ability to submit after busy");
    CHECK(mos_intents_finish_native(other, MOS_INTENT_OUTCOME_CANCELLED) == MOS_OK,
          "busy cleanup cancel failed");

    /* --- native open-book target + path helper -------------------------- */
    valid_intent(&valid, MOS_INTENT_OPEN_BOOK);
    req = 0;
    CHECK(api->intent_submit(NULL, &valid, (uint32_t)sizeof(valid), &req) == MOS_OK,
          "open-book submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.dispatch && d.native_target && d.request_id == req &&
              strcmp(d.target_id, "reader") == 0 && strcmp(d.source_id, "source") == 0,
          "open-book route wrong");
    dispatch_init(&again);
    CHECK(mos_intents_dispatch(&again, (uint32_t)sizeof(again), false) == MOS_OK &&
              again.request_id == 0, "native request dispatched twice");
    mos_intents_route_ack(req, true);
    CHECK(mos_intents_finish_native(req, MOS_INTENT_OUTCOME_OK) == MOS_OK,
          "native open-book finish failed");
    CHECK(mos_intents_finish_native(req, MOS_INTENT_OUTCOME_OK) == MOS_ERR_INVALID,
          "stale native finish accepted");
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.state == MOS_INTENT_STATE_DONE &&
              res.outcome == MOS_INTENT_OUTCOME_OK,
          "native open-book result wrong");

    char absolute[512];
    CHECK(mos_intents_resolve_user_path("user/notes/a.md", absolute, sizeof(absolute)) &&
              strstr(absolute, "/metalio/e-ink/user/notes/a.md") != NULL,
          "user path resolver wrong: %s", absolute);
    CHECK(!mos_intents_resolve_user_path("sd/Books/x", absolute, sizeof(absolute)) &&
              !mos_intents_resolve_user_path("user/../x", absolute, sizeof(absolute)),
          "user path resolver accepted escape");
    mos_abi_release_app();
}

/* Notebook handoff: a return-enabled edit request stays pending through the
 * whole Notes edit session (stub handler), resolves exactly once with the
 * truthful outcome, keeps fixed ownership/permission checks and is rejected on
 * the native submit seam. */
static void test_notebook_handoff(const char* sd) {
    apps_reset(sd);
    make_app(sd, "vault", "[\"user-read\",\"user-write\"]", NULL);
    make_app(sd, "notes", "[\"user-read\",\"user-write\"]",
             "[\"open-daily-note\",\"open-path\",\"edit-note\",\"edit-daily-note\"]");
    make_app(sd, "gallery", "[\"user-read\",\"user-write\"]",
             "[\"edit-note\",\"edit-daily-note\"]");
    mos_registry_scan();
    mos_abi_bind_app("vault");
    const struct mos_api* api = mos_abi_table();
    mos_intent_t intent;
    mos_intent_result_t res;
    mos_intent_dispatch_t d;
    mos_intent_t taken;
    uint32_t req = 0;

    valid_intent(&intent, MOS_INTENT_EDIT_NOTE);
    strcpy(intent.path, "user/notes/projects/plan.md");
    intent.flags = MOS_INTENT_FLAG_CREATE_NEW | MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
    CHECK(api->intent_submit(NULL, &intent, (uint32_t)sizeof(intent), &req) == MOS_OK &&
              req != 0, "vault edit-note submit failed");
    uint32_t other = 0;
    CHECK(api->intent_submit(NULL, &intent, (uint32_t)sizeof(intent), &other) ==
              MOS_ERR_BUSY, "second request during edit session not BUSY");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.dispatch && d.request_id == req && strcmp(d.target_id, "notes") == 0 &&
              strcmp(d.source_id, "vault") == 0 &&
              (d.intent.flags & (MOS_INTENT_FLAG_CREATE_NEW |
                                 MOS_INTENT_FLAG_RETURN_TO_ORIGIN)) ==
                  (MOS_INTENT_FLAG_CREATE_NEW | MOS_INTENT_FLAG_RETURN_TO_ORIGIN),
          "edit-note route wrong target=%s", d.target_id);
    mos_intents_route_ack(req, true);

    /* A declared but non-owner app cannot take/finish the notebook edit. */
    mos_abi_bind_app("gallery");
    api = mos_abi_table();
    memset(&taken, 0, sizeof(taken));
    taken.struct_size = (uint32_t)sizeof(taken);
    taken.version = MOS_INTENT_VERSION;
    CHECK(api->intent_take(NULL, req, &taken, (uint32_t)sizeof(taken)) == MOS_ERR_DENIED,
          "unrelated edit declaration took the notebook request");
    CHECK(api->intent_finish(NULL, req, MOS_INTENT_OUTCOME_OK) == MOS_ERR_DENIED,
          "unrelated edit declaration finished the notebook request");

    /* Stub Notes handler takes it and keeps editing: the request stays
     * pending and the slot stays BUSY until the user ends the session. */
    mos_abi_bind_app("notes");
    api = mos_abi_table();
    CHECK(api->intent_take(NULL, req, &taken, (uint32_t)sizeof(taken)) == MOS_OK &&
              taken.action == MOS_INTENT_EDIT_NOTE &&
              strcmp(taken.path, "user/notes/projects/plan.md") == 0 &&
              (taken.flags & MOS_INTENT_FLAG_CREATE_NEW) != 0,
          "notes handler could not take edge payload");
    CHECK(mos_intents_active_request_id() == req,
          "return-enabled edit finished before the edit session");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.request_id == 0, "pending edit request dispatched twice");
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.state == MOS_INTENT_STATE_PENDING,
          "handler status not pending during edit");
    CHECK(api->intent_finish(NULL, req, MOS_INTENT_OUTCOME_OK) == MOS_OK,
          "notes save finish failed");
    CHECK(mos_intents_active_request_id() == 0, "saved edit stayed active");
    mos_abi_bind_app("vault");
    api = mos_abi_table();
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.action == MOS_INTENT_EDIT_NOTE &&
              res.state == MOS_INTENT_STATE_DONE && res.outcome == MOS_INTENT_OUTCOME_OK,
          "vault saved outcome wrong");

    /* Cancel and failure finish exactly once with their truthful outcomes. */
    const uint32_t outcomes[] = {MOS_INTENT_OUTCOME_CANCELLED, MOS_INTENT_OUTCOME_FAILED};
    for (size_t i = 0; i < sizeof(outcomes) / sizeof(outcomes[0]); ++i) {
        mos_abi_bind_app("vault");
        api = mos_abi_table();
        valid_intent(&intent, MOS_INTENT_EDIT_DAILY_NOTE);
        intent.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
        req = 0;
        CHECK(api->intent_submit(NULL, &intent, (uint32_t)sizeof(intent), &req) == MOS_OK,
              "vault edit-daily submit failed");
        dispatch_init(&d);
        CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
                  d.dispatch && d.request_id == req && strcmp(d.target_id, "notes") == 0 &&
                  strcmp(d.intent.date, "2024-02-29") == 0,
              "edit-daily route wrong");
        mos_intents_route_ack(req, true);
        mos_abi_bind_app("notes");
        api = mos_abi_table();
        CHECK(api->intent_take(NULL, req, &taken, (uint32_t)sizeof(taken)) == MOS_OK &&
                  taken.action == MOS_INTENT_EDIT_DAILY_NOTE,
              "notes could not take daily edit");
        CHECK(mos_intents_active_request_id() == req,
              "daily edit finished before the session");
        CHECK(api->intent_finish(NULL, req, outcomes[i]) == MOS_OK,
              "notes daily finish failed");
        CHECK(api->intent_finish(NULL, req, outcomes[i]) == MOS_ERR_INVALID,
              "finish accepted twice");
        mos_abi_bind_app("vault");
        api = mos_abi_table();
        result_init(&res);
        CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
                  res.request_id == req && res.outcome == outcomes[i] &&
                  res.state == MOS_INTENT_STATE_DONE,
              "vault daily outcome wrong");
    }

    /* Handler closes without finish: runtime cancels, no orphan. */
    mos_abi_bind_app("vault");
    api = mos_abi_table();
    valid_intent(&intent, MOS_INTENT_EDIT_NOTE);
    intent.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
    req = 0;
    CHECK(api->intent_submit(NULL, &intent, (uint32_t)sizeof(intent), &req) == MOS_OK,
          "close-cancel submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.dispatch, "close-cancel dispatch failed");
    mos_intents_route_ack(req, true);
    mos_abi_bind_app("notes");
    api = mos_abi_table();
    CHECK(api->intent_take(NULL, req, &taken, (uint32_t)sizeof(taken)) == MOS_OK,
          "close-cancel take failed");
    mos_abi_release_app();
    CHECK(mos_intents_active_request_id() == 0, "closed edit orphaned");
    mos_abi_bind_app("vault");
    api = mos_abi_table();
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.outcome == MOS_INTENT_OUTCOME_CANCELLED,
          "closed edit outcome wrong");

    /* Native Reader submit seam stays on its old actions and rejects the
     * app-to-app notebook handoff. */
    mos_abi_release_app();
    valid_intent(&intent, MOS_INTENT_EDIT_NOTE);
    intent.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
    uint32_t native_id = 0;
    CHECK(mos_intents_submit_native("reader", &intent, (uint32_t)sizeof(intent),
                                    &native_id) == MOS_ERR_UNSUPPORTED,
          "native seam accepted edit-note");
    CHECK(native_id == 0 && mos_intents_active_request_id() == 0,
          "rejected native edit changed state");
    valid_intent(&intent, MOS_INTENT_EDIT_DAILY_NOTE);
    CHECK(mos_intents_submit_native("reader", &intent, (uint32_t)sizeof(intent),
                                    &native_id) == MOS_ERR_UNSUPPORTED,
          "native seam accepted edit-daily-note");
    CHECK(mos_intents_active_request_id() == 0, "rejected native daily changed state");
}

static void test_lifecycle_and_native(const char* sd) {
    apps_reset(sd);
    make_app(sd, "source", "[\"user-read\",\"user-write\"]", NULL);
    make_app(sd, "flashcards", "[\"user-read\"]", "[\"create-flashcard-draft\"]");
    make_app(sd, "phone", "[]", "[\"dial\"]");
    mos_registry_scan();
    mos_abi_bind_app("source");
    const struct mos_api* api = mos_abi_table();
    mos_intent_t draft;
    valid_intent(&draft, MOS_INTENT_CREATE_FLASHCARD);
    mos_intent_t dial;
    valid_intent(&dial, MOS_INTENT_DIAL);
    mos_intent_result_t res;
    mos_intent_dispatch_t d;
    uint32_t req = 0;

    /* Source closes before dispatch: queued request cancelled, no orphan. */
    CHECK(api->intent_submit(NULL, &dial, (uint32_t)sizeof(dial), &req) == MOS_OK,
          "queued submit failed");
    mos_abi_release_app();
    CHECK(mos_intents_active_request_id() == 0, "queued request orphaned on close");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.request_id == 0, "cancelled queued request dispatched");
    mos_abi_bind_app("source");
    api = mos_abi_table();
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.state == MOS_INTENT_STATE_DONE &&
              res.outcome == MOS_INTENT_OUTCOME_CANCELLED,
          "close cancel result wrong");
    uint32_t req2 = 0;
    CHECK(api->intent_submit(NULL, &dial, (uint32_t)sizeof(dial), &req2) == MOS_OK &&
              req2 != 0 && req2 != req, "relaunch reuse stale id");

    /* launch failure terminal outcome + no handler payload. */
    req = req2;
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.dispatch && strcmp(d.target_id, "phone") == 0 && d.request_id == req,
          "launch-failure setup wrong");
    mos_intents_route_ack(req, false);
    CHECK(mos_intents_active_request_id() == 0, "failed launch left active request");
    mos_abi_bind_app("phone");
    api = mos_abi_table();
    mos_intent_t taken;
    memset(&taken, 0, sizeof(taken));
    taken.struct_size = (uint32_t)sizeof(taken);
    taken.version = MOS_INTENT_VERSION;
    CHECK(api->intent_take(NULL, req, &taken, (uint32_t)sizeof(taken)) == MOS_ERR_INVALID,
          "failed launch left handler payload available");
    mos_abi_bind_app("source");
    api = mos_abi_table();
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.state == MOS_INTENT_STATE_DONE &&
              res.outcome == MOS_INTENT_OUTCOME_FAILED,
          "failed launch result wrong");

    /* Source app release during shell ROUTING must not cancel navigation. */
    req = 0;
    CHECK(api->intent_submit(NULL, &draft, (uint32_t)sizeof(draft), &req) == MOS_OK,
          "routing-close submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.dispatch && d.request_id == req, "routing-close dispatch failed");
    mos_abi_release_app();
    CHECK(mos_intents_active_request_id() == req, "shell route cancelled by source close");
    mos_intents_route_ack(req, true);
    mos_abi_bind_app("flashcards");
    api = mos_abi_table();
    CHECK(api->intent_take(NULL, req, &taken, (uint32_t)sizeof(taken)) == MOS_OK &&
              strcmp(taken.word, "Ephemeral") == 0,
          "handler could not take after source release");
    CHECK(api->intent_finish(NULL, req, MOS_INTENT_OUTCOME_OK) == MOS_OK,
          "handler finish after route failed");
    CHECK(mos_intents_active_request_id() == 0, "route finish stayed active");

    /* Handler closes without finish: cancelled; relaunch cannot reuse old id. */
    mos_abi_bind_app("source");
    api = mos_abi_table();
    req = 0;
    CHECK(api->intent_submit(NULL, &draft, (uint32_t)sizeof(draft), &req) == MOS_OK,
          "handler-close submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK && d.dispatch &&
              d.request_id == req, "handler-close dispatch failed");
    mos_intents_route_ack(req, true);
    mos_abi_bind_app("flashcards");
    api = mos_abi_table();
    mos_abi_release_app();
    CHECK(mos_intents_active_request_id() == 0, "handler close orphaned request");
    mos_abi_bind_app("flashcards");
    api = mos_abi_table();
    memset(&taken, 0, sizeof(taken));
    taken.struct_size = (uint32_t)sizeof(taken);
    taken.version = MOS_INTENT_VERSION;
    CHECK(api->intent_take(NULL, req, &taken, (uint32_t)sizeof(taken)) == MOS_ERR_INVALID,
          "relaunched handler took stale request");
    result_init(&res);
    CHECK(api->intent_status(NULL, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.outcome == MOS_INTENT_OUTCOME_CANCELLED,
          "handler close cancel result wrong");

    /* Native submit seam (native Reader): no app bind required, same owned
     * state machine, fixed target, status scoped to source. */
    mos_abi_release_app();
    uint32_t native_id = 0;
    CHECK(mos_intents_submit_native("bad id!", &draft, (uint32_t)sizeof(draft),
                                    &native_id) == MOS_ERR_INVALID,
          "invalid native source id accepted");
    CHECK(mos_intents_submit_native("reader", &draft, (uint32_t)sizeof(draft),
                                    &native_id) == MOS_OK && native_id != 0,
          "native submit failed");
    uint32_t busy_id = 0;
    CHECK(mos_intents_submit_native("reader", &draft, (uint32_t)sizeof(draft),
                                    &busy_id) == MOS_ERR_BUSY,
          "native second submit not BUSY");
    strcpy(draft.word, "NATIVE-MUTATED");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, (uint32_t)sizeof(d), false) == MOS_OK &&
              d.dispatch && d.request_id == native_id &&
              strcmp(d.source_id, "reader") == 0 &&
              strcmp(d.target_id, "flashcards") == 0 &&
              strcmp(d.intent.word, "Ephemeral") == 0,
          "native dispatch not owned/targeted");
    mos_intents_route_ack(native_id, true);
    mos_abi_bind_app("flashcards");
    api = mos_abi_table();
    CHECK(api->intent_take(NULL, native_id, &taken, (uint32_t)sizeof(taken)) == MOS_OK &&
              strcmp(taken.word, "Ephemeral") == 0,
          "handler take from native source failed");
    CHECK(api->intent_finish(NULL, native_id, MOS_INTENT_OUTCOME_OK) == MOS_OK,
          "handler finish from native source failed");
    result_init(&res);
    CHECK(mos_intents_status_app("reader", &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == native_id && res.state == MOS_INTENT_STATE_DONE &&
              res.outcome == MOS_INTENT_OUTCOME_OK,
          "native source status wrong");
    result_init(&res);
    CHECK(mos_intents_status_app("unrelated", &res, (uint32_t)sizeof(res)) ==
              MOS_ERR_DENIED, "unrelated native status not denied");
    CHECK(mos_intents_finish_native(native_id, MOS_INTENT_OUTCOME_OK) == MOS_ERR_INVALID,
          "stale native finish accepted");
    CHECK(mos_intents_active_request_id() == 0, "native lifecycle orphan");

    /* Real launch order: app main runs before the shell's route ack. */
    valid_intent(&draft, MOS_INTENT_CREATE_FLASHCARD);
    uint32_t startup_id = 0;
    CHECK(mos_intents_submit_native("reader", &draft, sizeof(draft), &startup_id) == MOS_OK,
          "startup submit failed");
    dispatch_init(&d);
    CHECK(mos_intents_dispatch(&d, sizeof(d), false) == MOS_OK && d.dispatch,
          "startup dispatch failed");
    memset(&taken, 0, sizeof(taken));
    taken.struct_size = sizeof(taken);
    taken.version = MOS_INTENT_VERSION;
    CHECK(api->intent_take(NULL, startup_id, &taken, sizeof(taken)) == MOS_OK &&
              strcmp(taken.word, draft.word) == 0,
          "handler cannot take draft during app main before route ack");
    CHECK(api->intent_finish(NULL, startup_id, MOS_INTENT_OUTCOME_CANCELLED) == MOS_OK,
          "handler cannot cancel during app main before route ack");
    mos_intents_route_ack(startup_id, true);
    result_init(&res);
    CHECK(mos_intents_status_app("reader", &res, sizeof(res)) == MOS_OK &&
              res.request_id == startup_id && res.outcome == MOS_INTENT_OUTCOME_CANCELLED,
          "late launch ack overwrote synchronous completion");
    mos_abi_release_app();
}

int test_intents(const char* sd) {
    s_failures = 0;
    mos_host_set_sd_root(sd);
    CHECK(mos_intents_init(), "intent mutex not initialized");
    mos_intents_reset();
    test_manifest_declarations();
    test_validation_and_abi(sd);
    test_permissions_and_routes(sd);
    test_notebook_handoff(sd);
    test_lifecycle_and_native(sd);
    return s_failures;
}
