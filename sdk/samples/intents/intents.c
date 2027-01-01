/* Typed-intent simulator contract consumer (P1-05).
 *
 * Exercises the public appended ABI: feature check, validation errors,
 * owned-payload submit, one-in-flight BUSY, status/request-id, source take/
 * finish denial, and graceful fallback for a shorter old table, missing
 * capability bit and NULL field pointer. No private app APIs or reader state.
 */
#include <stddef.h>
#include <string.h>

#include "mos_api.h"

static bool intent_api_ready(const struct mos_api* api) {
    if (api == NULL || api->abi_version < 2) return false;
    if (!MOS_HAS_FIELD(api, intent_submit) || !MOS_HAS_FIELD(api, intent_status) ||
        !MOS_HAS_FIELD(api, intent_take) || !MOS_HAS_FIELD(api, intent_finish)) {
        return false;
    }
    if ((api->caps & MOS_CAP_INTENTS) == 0) return false;
    return api->intent_submit != NULL && api->intent_status != NULL &&
           api->intent_take != NULL && api->intent_finish != NULL;
}

static mos_result_t try_submit(const struct mos_api* api, const mos_intent_t* intent,
                               uint32_t* request_id) {
    if (!intent_api_ready(api)) return MOS_ERR_UNSUPPORTED;
    return api->intent_submit(api->host_context, intent, (uint32_t)sizeof(*intent),
                              request_id);
}

static mos_result_t try_status(const struct mos_api* api, mos_intent_result_t* out,
                               uint32_t size) {
    if (!intent_api_ready(api)) return MOS_ERR_UNSUPPORTED;
    return api->intent_status(api->host_context, out, size);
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

static void source_context_init(mos_reading_context_t* source) {
    memset(source, 0, sizeof(*source));
    source->struct_size = (uint32_t)sizeof(*source);
    source->version = MOS_READING_CONTEXT_VERSION;
    source->flags = MOS_READING_CTX_ACTIVE | MOS_READING_CTX_HAS_BOOK_ID |
                    MOS_READING_CTX_HAS_CHAPTER | MOS_READING_CTX_HAS_PAGE |
                    MOS_READING_CTX_HAS_QUOTE;
    source->chapter_index = 3;
    source->page = 12;
    source->offset = -1;
    source->percent_x10 = -1;
    source->reserved = 0;
    strcpy(source->book_id, "dune-01");
    strcpy(source->title, "Dune");
    strcpy(source->author, "Frank Herbert");
    strcpy(source->chapter_title, "Chapter Three");
    strcpy(source->quote, "Selected passage");
}

int mos_app_main(int argc, char** argv) {
    if (argc != 1 || argv == NULL || argv[0] == NULL) return 1;
    const struct mos_api* api = (const struct mos_api*)argv[0];
    int passed = 0;

#define CHECK(cond, code)                                                       \
    do {                                                                        \
        if (!(cond)) return (code);                                             \
        ++passed;                                                               \
    } while (0)

    CHECK(intent_api_ready(api), 2);
    CHECK((api->caps & MOS_CAP_INTENT_NOTE_HANDOFF) != 0, 34);

    /* Idle status before any request: explicitly no request. */
    mos_intent_result_t res;
    result_init(&res);
    CHECK(try_status(api, &res, (uint32_t)sizeof(res)) == MOS_OK, 3);
    CHECK(res.state == MOS_INTENT_STATE_IDLE && res.request_id == 0 &&
              res.outcome == MOS_INTENT_OUTCOME_NONE,
          4);

    mos_intent_t intent;
    uint32_t req = 0;

    /* Header/size/version/action validation before any request is accepted. */
    intent_init(&intent, MOS_INTENT_CREATE_FLASHCARD);
    CHECK(try_submit(api, NULL, &req) == MOS_ERR_INVALID, 5);
    CHECK(api->intent_submit(api->host_context, &intent,
                             (uint32_t)sizeof(intent) - 1u, &req) == MOS_ERR_INVALID,
          6);
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 7);
    intent_init(&intent, MOS_INTENT_DIAL);
    intent.struct_size = 0;
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 8);
    intent_init(&intent, MOS_INTENT_CREATE_FLASHCARD);
    intent.version = 99;
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_UNSUPPORTED, 9);
    intent_init(&intent, 99);
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_UNSUPPORTED, 10);

    intent_init(&intent, MOS_INTENT_OPEN_DAILY_NOTE);
    strcpy(intent.date, "2026-02-30");
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 11);
    intent_init(&intent, MOS_INTENT_OPEN_PATH);
    strcpy(intent.path, "sd/Books/x.epub");
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 12);
    intent_init(&intent, MOS_INTENT_LOOKUP_WORD);
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 13);
    intent_init(&intent, MOS_INTENT_CREATE_FLASHCARD);
    strcpy(intent.word, "Ephemeral");
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 14);
    intent_init(&intent, MOS_INTENT_DIAL);
    strcpy(intent.number, "12ab");
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 15);
    intent_init(&intent, MOS_INTENT_DIAL);
    memset(intent.number, '1', sizeof(intent.number));
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 16);
    intent_init(&intent, MOS_INTENT_CREATE_FLASHCARD);
    memset(intent.word, 'w', sizeof(intent.word));
    strcpy(intent.definition, "Def");
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 17);

    /* Notebook handoff (P1-05b) validation parity; invalid requests must not
     * occupy the single in-flight slot before the valid flashcard submit. */
    intent_init(&intent, MOS_INTENT_EDIT_NOTE);
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 35);
    intent_init(&intent, MOS_INTENT_EDIT_NOTE);
    strcpy(intent.path, "user/other/a.md");
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 36);
    intent_init(&intent, MOS_INTENT_EDIT_NOTE);
    strcpy(intent.path, "user/notes/../a.md");
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 37);
    intent_init(&intent, MOS_INTENT_EDIT_NOTE);
    strcpy(intent.path, "user/notes/a.txt");
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 38);
    intent_init(&intent, MOS_INTENT_EDIT_NOTE);
    strcpy(intent.path, "user/notes/sub/a.md");
    intent.flags = (uint32_t)0x80000000u;
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 39);
    intent_init(&intent, MOS_INTENT_EDIT_DAILY_NOTE);
    strcpy(intent.date, "2026-02-30");
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 40);
    intent_init(&intent, MOS_INTENT_EDIT_DAILY_NOTE);
    strcpy(intent.date, "2026-02-28");
    intent.flags = MOS_INTENT_FLAG_CREATE_NEW;
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 41);
    intent_init(&intent, MOS_INTENT_OPEN_PATH);
    strcpy(intent.path, "user/notes/a.md");
    intent.flags = MOS_INTENT_FLAG_CREATE_NEW;
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 42);
    intent_init(&intent, MOS_INTENT_OPEN_PATH);
    strcpy(intent.path, "user/notes/a.md");
    intent.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 43);
    intent_init(&intent, MOS_INTENT_EDIT_NOTE);
    strcpy(intent.path, "user/notes/a.md/");
    CHECK(try_submit(api, &intent, &req) == MOS_ERR_INVALID, 44);

    /* Valid flashcard draft with owned P1-02 source context, then BUSY. */
    intent_init(&intent, MOS_INTENT_CREATE_FLASHCARD);
    strcpy(intent.word, "Ephemeral");
    strcpy(intent.definition, "Lasting for a very short time.");
    strcpy(intent.deck, "GRE");
    intent.flags = MOS_INTENT_FLAG_HAS_SOURCE;
    source_context_init(&intent.source);
    CHECK(try_submit(api, &intent, &req) == MOS_OK && req != 0, 18);
    /* Mutating the caller's copy after submit must not affect the host copy;
     * the consumer still observes the same request id via status. */
    strcpy(intent.word, "MUTATED");
    strcpy(intent.definition, "MUTATED");
    CHECK(try_status(api, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.action == MOS_INTENT_CREATE_FLASHCARD &&
              res.state == MOS_INTENT_STATE_PENDING &&
              res.outcome == MOS_INTENT_OUTCOME_NONE,
          19);

    mos_intent_t second = {0};
    second.struct_size = (uint32_t)sizeof(second);
    second.version = MOS_INTENT_VERSION;
    second.action = MOS_INTENT_DIAL;
    second.chapter_index = -1;
    second.page = -1;
    strcpy(second.number, "+15551234567");
    uint32_t other = 0;
    CHECK(try_submit(api, &second, &other) == MOS_ERR_BUSY, 20);

    /* Source is not the registered handler: take/finish denied; stale id
     * returns INVALID and cannot touch the active request. */
    mos_intent_t taken;
    memset(&taken, 0, sizeof(taken));
    taken.struct_size = (uint32_t)sizeof(taken);
    taken.version = MOS_INTENT_VERSION;
    CHECK(api->intent_take(api->host_context, req, &taken,
                           (uint32_t)sizeof(taken)) == MOS_ERR_DENIED,
          21);
    CHECK(api->intent_finish(api->host_context, req,
                             MOS_INTENT_OUTCOME_OK) == MOS_ERR_DENIED,
          22);
    CHECK(api->intent_finish(api->host_context, req + 1,
                             MOS_INTENT_OUTCOME_OK) == MOS_ERR_INVALID,
          23);
    CHECK(try_status(api, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.state == MOS_INTENT_STATE_PENDING,
          24);

    /* Output header validation leaves caller bytes untouched on error. */
    mos_intent_result_t bad = {0};
    bad.struct_size = (uint32_t)sizeof(bad);
    bad.version = 99;
    bad.request_id = 0x12345678u;
    CHECK(try_status(api, &bad, (uint32_t)sizeof(bad)) == MOS_ERR_UNSUPPORTED &&
              bad.request_id == 0x12345678u,
          25);
    result_init(&bad);
    bad.struct_size = 8;
    bad.request_id = 0x12345678u;
    CHECK(try_status(api, &bad, (uint32_t)sizeof(bad)) == MOS_ERR_INVALID &&
              bad.request_id == 0x12345678u,
          26);

    /* Shorter old table (cut before intent fields): old reading_context field
     * still has its old offset; intents fall back as unsupported. */
    struct mos_api old = *api;
    old.struct_size = (uint32_t)offsetof(struct mos_api, intent_submit);
    CHECK(!MOS_HAS_FIELD(&old, intent_submit), 27);
    CHECK(MOS_HAS_FIELD(&old, reading_context_get), 28);
    CHECK(try_submit(&old, &second, &other) == MOS_ERR_UNSUPPORTED, 29);
    result_init(&res);
    CHECK(try_status(&old, &res, (uint32_t)sizeof(res)) == MOS_ERR_UNSUPPORTED, 30);

    /* Missing capability bit and NULL pointer both degrade explicitly. */
    old = *api;
    old.caps &= ~(mos_caps_t)MOS_CAP_INTENTS;
    CHECK(try_submit(&old, &second, &other) == MOS_ERR_UNSUPPORTED, 31);
    old = *api;
    old.intent_submit = NULL;
    CHECK(try_submit(&old, &second, &other) == MOS_ERR_UNSUPPORTED, 32);
    old = *api;
    old.intent_finish = NULL;
    CHECK(!intent_api_ready(&old), 33);

    if (api->label != NULL && api->root != NULL) {
        char text[96];
        char digits[8];
        int n = passed;
        int d = 0;
        do {
            digits[d++] = (char)('0' + (n % 10));
            n /= 10;
        } while (n > 0 && d < (int)sizeof(digits) - 1);
        char* out = text;
        const char* prefix = "Intent API: ";
        while (*prefix) *out++ = *prefix++;
        while (d > 0) *out++ = digits[--d];
        const char* suffix = " checks passed";
        while (*suffix) *out++ = *suffix++;
        *out = '\0';
        mos_rect_t rect = {24, 24, 620, 160};
        api->label(api->host_context, api->root(api->host_context), rect, text);
    }
    return 0;
#undef CHECK
}
