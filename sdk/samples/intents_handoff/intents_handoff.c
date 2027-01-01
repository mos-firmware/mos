/* Notebook handoff consumer (P1-05b parity sample).
 *
 * Exercises the public appended capability/actions/flags against the
 * simulator: feature check, invalid path rejection without consuming the
 * in-flight slot, a valid edit-note with CREATE_NEW|RETURN_TO_ORIGIN, pending
 * status/request id, BUSY, and source take/finish denial. It never writes a
 * note; the host only validates and routes the request.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "mos_api.h"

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

int mos_app_main(int argc, char** argv) {
    if (argc != 1 || argv == NULL || argv[0] == NULL) return 1;
    const struct mos_api* api = (const struct mos_api*)argv[0];
    int passed = 0;

#define CHECK(cond, code)                                                       \
    do {                                                                        \
        if (!(cond)) return (code);                                             \
        ++passed;                                                               \
    } while (0)

    CHECK(api != NULL && api->abi_version >= 2, 2);
    CHECK(MOS_HAS_FIELD(api, intent_submit) && MOS_HAS_FIELD(api, intent_status) &&
              MOS_HAS_FIELD(api, intent_take) && MOS_HAS_FIELD(api, intent_finish) &&
              api->intent_submit != NULL && api->intent_status != NULL &&
              api->intent_take != NULL && api->intent_finish != NULL,
          3);
    CHECK((api->caps & MOS_CAP_INTENTS) != 0 &&
              (api->caps & MOS_CAP_INTENT_NOTE_HANDOFF) != 0,
          4);

    uint32_t req = 0;
    mos_intent_t bad;
    intent_init(&bad, MOS_INTENT_EDIT_NOTE);
    strcpy(bad.path, "user/notes/../escape.md");
    CHECK(api->intent_submit(api->host_context, &bad, (uint32_t)sizeof(bad), &req) ==
              MOS_ERR_INVALID,
          5);

    mos_intent_t intent;
    intent_init(&intent, MOS_INTENT_EDIT_NOTE);
    strcpy(intent.path, "user/notes/sub/new-note.md");
    intent.flags = MOS_INTENT_FLAG_CREATE_NEW | MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
    CHECK(api->intent_submit(api->host_context, &intent, (uint32_t)sizeof(intent), &req) ==
                  MOS_OK &&
              req != 0,
          6);

    mos_intent_result_t res;
    result_init(&res);
    CHECK(api->intent_status(api->host_context, &res, (uint32_t)sizeof(res)) == MOS_OK &&
              res.request_id == req && res.action == MOS_INTENT_EDIT_NOTE &&
              res.state == MOS_INTENT_STATE_PENDING &&
              res.outcome == MOS_INTENT_OUTCOME_NONE,
          7);

    mos_intent_t taken;
    memset(&taken, 0, sizeof(taken));
    taken.struct_size = (uint32_t)sizeof(taken);
    taken.version = MOS_INTENT_VERSION;
    CHECK(api->intent_take(api->host_context, req, &taken, (uint32_t)sizeof(taken)) ==
              MOS_ERR_DENIED,
          8);
    CHECK(api->intent_finish(api->host_context, req, MOS_INTENT_OUTCOME_OK) ==
              MOS_ERR_DENIED,
          9);
    CHECK(api->intent_finish(api->host_context, req + 1u, MOS_INTENT_OUTCOME_OK) ==
              MOS_ERR_INVALID,
          10);

    mos_intent_t second;
    intent_init(&second, MOS_INTENT_EDIT_DAILY_NOTE);
    strcpy(second.date, "2026-12-17");
    second.flags = MOS_INTENT_FLAG_RETURN_TO_ORIGIN;
    uint32_t other = 0;
    CHECK(api->intent_submit(api->host_context, &second, (uint32_t)sizeof(second),
                             &other) == MOS_ERR_BUSY,
          11);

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
        const char* prefix = "Notebook handoff: ";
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
