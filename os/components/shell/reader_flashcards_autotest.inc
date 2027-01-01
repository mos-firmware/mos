/* P3-12 test-only emulator journey: native Reader -> installed Flashcards.
 *
 * Opt-in through -DMOS_READER_FLASHCARDS_AUTOTEST=ON (absent from release
 * builds). Runs as a small state machine stepped from mos_shell_pump() on the
 * UI task so the real shell intent pump, real installed Flashcards 0.3 app and
 * real FAT app-data file are exercised between steps. The isolated emulator SD
 * tree is provisioned by tools/emu/reader_flashcards/run.sh with the real
 * Flashcards .mospkg under metalio/e-ink/apps; the boot installer installs it
 * exactly as on a device. No app code is compiled into the OS.
 */
#ifdef MOS_READER_FLASHCARDS_AUTOTEST
#include "mos_rt.h"

#define RF_TAG "mos.rf.test"
#define RF_BOOK_PATH "/sdcard/metalio/e-ink/books/mos_rf.txt"
#define RF_APP_ROOT "/sdcard/metalio/e-ink/apps/flashcards"
#define RF_APP_ELF RF_APP_ROOT "/flashcards.elf"
#define RF_APP_ELF_HIDDEN RF_APP_ROOT "/flashcards.elf.hidden"
#define RF_MANIFEST_PATH RF_APP_ROOT "/manifest.json"
#define RF_CARDS_PATH RF_APP_ROOT "/data/cards.jsonl"
#define RF_CARDS_TMP RF_APP_ROOT "/data/cards.jsonl.tmp"

#define RF_CARDS_BUF 2048
#define RF_MANIFEST_BUF 2048
#define RF_DEF_BUF 640
#define RF_STEP_MS 50

static const char kRfOldManifest[] =
    "{\n"
    "  \"id\": \"flashcards\",\n"
    "  \"name\": \"Flashcards\",\n"
    "  \"nameEn\": \"Flashcards\",\n"
    "  \"version\": \"0.3.0\",\n"
    "  \"abiVersion\": 2,\n"
    "  \"entry\": \"flashcards.elf\",\n"
    "  \"permissions\": [\"user-read\"]\n"
    "}\n";
static const char kRfCorruptDeck[] = "{garbage not json\n";

static bool s_rf_started;
static bool s_rf_done;
static bool s_rf_failed;
static int s_rf_step;
static int s_rf_fail_count;
static uint32_t s_rf_last_tick;
static char s_rf_seed_def[RF_DEF_BUF];
static char s_rf_expected_back[RF_DEF_BUF + 32];
static char s_rf_bound_def[RF_DEF_BUF];
static char s_rf_cards_snap[RF_CARDS_BUF];
static bool s_rf_snap_missing;
static char s_rf_manifest_orig[RF_MANIFEST_BUF];
static uint32_t s_rf_page_hash;
static int s_rf_chapter = -1;
static int s_rf_page = -1;
static uint32_t s_rf_req_id;

static bool rf_expect(bool cond, const char* what) {
    if (cond) {
        ESP_LOGI(RF_TAG, "check PASS %s", what);
        return true;
    }
    ++s_rf_fail_count;
    s_rf_failed = true;
    ESP_LOGE(RF_TAG, "check FAIL %s step=%d", what, s_rf_step - 1);
    return false;
}

#define RF_REQUIRE(cond, what)                 \
    do {                                       \
        if (!rf_expect((cond) != 0, (what))) { \
            return;                            \
        }                                      \
    } while (0)

/* --------------------------------------------------------------- files -- */

static bool rf_file_exists(const char* path) {
    return path != NULL && access(path, F_OK) == 0;
}

static bool rf_is_dir(const char* path) {
    struct stat st;
    return path != NULL && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int rf_read_file(const char* path, char* out, int cap) {
    if (path == NULL || out == NULL || cap <= 1) return -1;
    out[0] = '\0';
    FILE* f = fopen(path, "rb");
    if (f == NULL) return -1;
    int total = 0;
    while (total < cap - 1) {
        const size_t n = fread(out + total, 1, (size_t)(cap - 1 - total), f);
        if (n == 0) break;
        total += (int)n;
    }
    const bool more = fgetc(f) != EOF;
    fclose(f);
    out[total] = '\0';
    return more ? -2 : total;
}

static bool rf_write_file(const char* path, const char* text) {
    if (path == NULL || text == NULL) return false;
    FILE* f = fopen(path, "wb");
    if (f == NULL) return false;
    const size_t len = strlen(text);
    bool ok = fwrite(text, 1, len, f) == len;
    if (ok && fflush(f) != 0) ok = false;
    if (ok) fsync(fileno(f));
    if (fclose(f) != 0) ok = false;
    return ok;
}

static bool rf_snapshot_cards(void) {
    const int n = rf_read_file(RF_CARDS_PATH, s_rf_cards_snap, (int)sizeof(s_rf_cards_snap));
    if (n == -2) return false;
    s_rf_snap_missing = n < 0;
    if (s_rf_snap_missing) s_rf_cards_snap[0] = '\0';
    return true;
}

static bool rf_restore_cards_snapshot(void) {
    if (s_rf_snap_missing) {
        if (!rf_file_exists(RF_CARDS_PATH)) return true;
        return remove(RF_CARDS_PATH) == 0;
    }
    return rf_write_file(RF_CARDS_PATH, s_rf_cards_snap);
}

static bool rf_cards_unchanged(void) {
    static char current[RF_CARDS_BUF];
    const int n = rf_read_file(RF_CARDS_PATH, current, (int)sizeof(current));
    if (n == -2) return false;
    if (s_rf_snap_missing) return n < 0;
    return n >= 0 && strcmp(current, s_rf_cards_snap) == 0;
}

static bool rf_cards_contains(const char* needle) {
    static char current[RF_CARDS_BUF];
    if (needle == NULL) return false;
    const int n = rf_read_file(RF_CARDS_PATH, current, (int)sizeof(current));
    if (n < 0) return false;
    return strstr(current, needle) != NULL;
}

static bool rf_cards_equals(const char* text) {
    static char current[RF_CARDS_BUF];
    const int n = rf_read_file(RF_CARDS_PATH, current, (int)sizeof(current));
    return n >= 0 && text != NULL && strcmp(current, text) == 0;
}

static bool rf_snapshot_manifest(void) {
    const int n = rf_read_file(RF_MANIFEST_PATH, s_rf_manifest_orig,
                               (int)sizeof(s_rf_manifest_orig));
    return n > 0;
}

static bool rf_manifest_old(void) {
    if (!rf_write_file(RF_MANIFEST_PATH, kRfOldManifest)) return false;
    mos_registry_scan();
    const mos_app_record_t* rec = mos_registry_find("flashcards");
    return rec != NULL &&
           (rec->intents & mos_intents_action_bit(MOS_INTENT_CREATE_FLASHCARD)) == 0;
}

static bool rf_manifest_restore(void) {
    if (!rf_write_file(RF_MANIFEST_PATH, s_rf_manifest_orig)) return false;
    mos_registry_scan();
    const mos_app_record_t* rec = mos_registry_find("flashcards");
    return rec != NULL &&
           (rec->intents & mos_intents_action_bit(MOS_INTENT_CREATE_FLASHCARD)) != 0;
}

static bool rf_hide_elf(bool hide) {
    return hide ? rename(RF_APP_ELF, RF_APP_ELF_HIDDEN) == 0
                : rename(RF_APP_ELF_HIDDEN, RF_APP_ELF) == 0;
}

/* ----------------------------------------------------------- UI lookup -- */

static lv_obj_t* rf_find_label(lv_obj_t* obj, const char* text, bool contains) {
    if (obj == NULL || text == NULL || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        return NULL;
    }
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char* t = lv_label_get_text(obj);
        if (t != NULL && (contains ? strstr(t, text) != NULL : strcmp(t, text) == 0)) {
            return obj;
        }
    }
    const uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t* hit = rf_find_label(lv_obj_get_child(obj, (int32_t)i), text, contains);
        if (hit != NULL) return hit;
    }
    return NULL;
}

static bool rf_has_label_exact(const char* text) {
    return rf_find_label(mos_shell_app_root(), text, false) != NULL;
}

static bool rf_has_label_contains(const char* text) {
    return rf_find_label(mos_shell_app_root(), text, true) != NULL;
}

static bool rf_click_label(const char* text) {
    lv_obj_t* obj = rf_find_label(mos_shell_app_root(), text, false);
    if (obj == NULL) return false;
    while (obj != NULL && !lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE)) {
        obj = lv_obj_get_parent(obj);
    }
    if (obj == NULL) return false;
    lv_obj_send_event(obj, LV_EVENT_CLICKED, NULL);
    return true;
}

static void rf_collect_textareas(lv_obj_t* obj, lv_obj_t** out, int max, int* count) {
    if (obj == NULL || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) || *count >= max) {
        return;
    }
    if (lv_obj_check_type(obj, &lv_textarea_class)) {
        out[(*count)++] = obj;
    }
    const uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n && *count < max; ++i) {
        rf_collect_textareas(lv_obj_get_child(obj, (int32_t)i), out, max, count);
    }
}

static int rf_get_textareas(lv_obj_t** out, int max) {
    int count = 0;
    if (out == NULL || max <= 0) return 0;
    for (int i = 0; i < max; ++i) out[i] = NULL;
    rf_collect_textareas(mos_shell_app_root(), out, max, &count);
    return count;
}

static bool rf_editor_fields_match(const char* front, const char* back, const char* deck) {
    lv_obj_t* ta[4] = {NULL, NULL, NULL, NULL};
    if (rf_get_textareas(ta, 4) != 3) return false;
    return strcmp(lv_textarea_get_text(ta[0]), front) == 0 &&
           strcmp(lv_textarea_get_text(ta[1]), back) == 0 &&
           strcmp(lv_textarea_get_text(ta[2]), deck) == 0;
}

static bool rf_set_field(int index, const char* text) {
    lv_obj_t* ta[4] = {NULL, NULL, NULL, NULL};
    if (index < 0 || index > 2 || text == NULL) return false;
    if (rf_get_textareas(ta, 4) != 3) return false;
    lv_textarea_set_text(ta[index], text);
    return strcmp(lv_textarea_get_text(ta[index]), text) == 0;
}

static bool rf_app_flashcards_running(void) {
    const char* id = mos_app_running_id();
    return mos_shell_mode() == MOS_UI_APP && id != NULL && strcmp(id, "flashcards") == 0;
}

/* ------------------------------------------------------------- reader -- */

static uint32_t rf_page_hash(void) {
    mos_reader_page_t page;
    if (!mos_reader_page(&page) || page.pixels == NULL || page.width <= 0 || page.height <= 0) {
        return 0;
    }
    uint32_t hash = 2166136261u;
    int ink = 0;
    for (int i = 0; i < page.width * page.height; ++i) {
        ink += page.pixels[i] < 128;
        hash = (hash ^ page.pixels[i]) * 16777619u;
    }
    return ink > 100 ? hash : 0;
}

static bool rf_context_quote_is(const char* want) {
    static mos_reading_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.version = MOS_READING_CONTEXT_VERSION;
    if (mos_reading_context_copy(&ctx, sizeof(ctx)) != MOS_OK) return false;
    if ((ctx.flags & MOS_READING_CTX_ACTIVE) == 0) return false;
    if (want == NULL) return (ctx.flags & MOS_READING_CTX_HAS_QUOTE) == 0;
    return (ctx.flags & MOS_READING_CTX_HAS_QUOTE) != 0 && strcmp(ctx.quote, want) == 0;
}

static bool rf_capture_position(void) {
    s_rf_page_hash = rf_page_hash();
    reader_position(&s_rf_chapter, &s_rf_page);
    return s_rf_page_hash != 0;
}

static bool rf_ensure_fixture_book(void) {
    static const char text[] = "dog dog dog\n";
    if (rf_file_exists(RF_BOOK_PATH)) {
        static char current[32];
        const int n = rf_read_file(RF_BOOK_PATH, current, (int)sizeof(current));
        if (n == (int)(sizeof(text) - 1) && strcmp(current, text) == 0) return true;
    }
    return rf_write_file(RF_BOOK_PATH, text);
}

static bool rf_open_reader_dog(void) {
    mkdir("/sdcard/metalio/e-ink/books", 0777);
    if (!rf_ensure_fixture_book()) return false;
    if (!mos_shell_reader_request_open(RF_BOOK_PATH, 0, NULL)) return false;
    if (!mos_shell_open_app("reader")) return false;
    if (mos_shell_mode() != MOS_UI_APP || !mos_shell_reader_visible() || !s_reading) {
        return false;
    }
    if (strcasecmp(s_path, RF_BOOK_PATH) != 0) return false;
    static mos_reader_page_t pg;
    if (!mos_reader_page(&pg) || pg.pixels == NULL) return false;
    static mos_reader_selection_t sel;
    bool found = false;
    int hx = 0, hy = 0;
    for (int y = 0; y < pg.height && !found; y += 4) {
        for (int x = 0; x < pg.width; x += 4) {
            memset(&sel, 0, sizeof(sel));
            if (mos_reader_select_word_at(x, y, &sel) &&
                strcasecmp(sel.word, "dog") == 0 && sel.rect_count > 0) {
                hx = sel.rects[0].x + sel.rects[0].w / 2;
                hy = sel.rects[0].y + sel.rects[0].h / 2;
                found = true;
                break;
            }
        }
    }
    if (!found) return false;
    vocab_select_at(hx, hy);
    if (!s_selection.active || strcmp(s_selection.selection.word, "dog") != 0 ||
        !s_selection.can_flashcard || s_selection.definition[0] == '\0' ||
        s_sel_layer == NULL) {
        return false;
    }
    snprintf(s_rf_seed_def, sizeof(s_rf_seed_def), "%s", s_selection.definition);
    return rf_capture_position();
}

static bool rf_check_reader_restored(void) {
    bool ok = rf_expect(mos_shell_mode() == MOS_UI_APP && mos_shell_reader_visible() &&
                            s_reading && s_page != NULL,
                        "Reader foreground after handler return");
    ok &= rf_expect(strcasecmp(s_path, RF_BOOK_PATH) == 0, "returned to exact book path");
    const uint32_t hash = rf_page_hash();
    ok &= rf_expect(hash != 0 && hash == s_rf_page_hash, "returned to exact page hash");
    int ch = -1, pg = -1;
    reader_position(&ch, &pg);
    ok &= rf_expect(ch == s_rf_chapter && pg == s_rf_page,
                    "returned to exact chapter and page context");
    ok &= rf_expect(s_selection.active &&
                        strcmp(s_selection.selection.word, "dog") == 0 &&
                        s_selection.can_flashcard &&
                        s_selection.definition[0] != '\0' && s_sel_layer != NULL,
                    "selected word and popup restored");
    ok &= rf_expect(strcmp(s_selection.definition, s_rf_seed_def) == 0,
                    "selected definition restored");
    ok &= rf_expect(rf_context_quote_is("dog"), "reading context quote restored");
    return ok;
}

static bool rf_check_editor_prefilled_initial(void) {
    lv_obj_t* ta[4] = {NULL, NULL, NULL, NULL};
    const int n = rf_get_textareas(ta, 4);
    bool ok = rf_expect(n == 3, "Flashcards editor shows front/back/deck fields");
    if (n == 3) {
        ok &= rf_expect(strcmp(lv_textarea_get_text(ta[0]), "dog") == 0,
                        "front prefilled with selected word");
        ok &= rf_expect(strcmp(lv_textarea_get_text(ta[1]), s_rf_seed_def) == 0,
                        "back prefilled with definition");
        ok &= rf_expect(strcmp(lv_textarea_get_text(ta[2]), "Vocabulary") == 0,
                        "deck prefilled with suggested Vocabulary");
    }
    ok &= rf_expect(rf_has_label_exact("New card"), "editor title is New card");
    ok &= rf_expect(rf_has_label_exact("Line breaks allowed"),
                    "multiline back hint uses text_area_ex");
    ok &= rf_expect(rf_has_label_exact("default"), "default deck chip visible");
    ok &= rf_expect(rf_has_label_exact("Vocabulary"), "Vocabulary deck chip visible");
    ok &= rf_expect(rf_has_label_exact("Save") && rf_has_label_exact("Cancel"),
                    "Save and Cancel visible");
    ok &= rf_expect(!rf_has_label_exact("Delete"), "Delete hidden during capture");
    return ok;
}

/* -------------------------------------------------------------- intent -- */

static bool rf_check_outcome(uint32_t want, uint32_t req) {
    static mos_intent_result_t res;
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    res.version = MOS_INTENT_VERSION;
    const mos_result_t rc = mos_intents_status_app("reader", &res, (uint32_t)sizeof(res));
    bool ok = rf_expect(rc == MOS_OK && res.state == MOS_INTENT_STATE_DONE &&
                            res.action == MOS_INTENT_CREATE_FLASHCARD,
                        "intent reached terminal DONE for native reader");
    ok &= rf_expect(res.outcome == want, "intent outcome matches expected");
    ok &= rf_expect(req == 0 || res.request_id == req,
                    "intent result request id matches");
    ok &= rf_expect(res.detail[0] != '\0', "intent result carries detail text");
    ok &= rf_expect(mos_intents_active_request_id() == 0,
                    "no active intent request remains");
    return ok;
}

static bool rf_check_pending(uint32_t req) {
    static mos_intent_result_t res;
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    res.version = MOS_INTENT_VERSION;
    const mos_result_t rc = mos_intents_status_app("reader", &res, (uint32_t)sizeof(res));
    return rc == MOS_OK && res.state == MOS_INTENT_STATE_PENDING &&
           res.action == MOS_INTENT_CREATE_FLASHCARD && res.request_id == req &&
           mos_intents_active_request_id() == req;
}

static mos_result_t rf_submit_parts(const char* word, const char* definition,
                                    const char* deck, uint32_t* req_out) {
    static mos_intent_t draft;
    memset(&draft, 0, sizeof(draft));
    draft.struct_size = (uint32_t)sizeof(draft);
    draft.version = MOS_INTENT_VERSION;
    draft.action = MOS_INTENT_CREATE_FLASHCARD;
    draft.chapter_index = -1;
    draft.page = -1;
    snprintf(draft.word, sizeof(draft.word), "%s", word != NULL ? word : "");
    snprintf(draft.definition, sizeof(draft.definition), "%s",
             definition != NULL ? definition : "");
    snprintf(draft.deck, sizeof(draft.deck), "%s", deck != NULL ? deck : "");
    return mos_intents_submit_native("reader", &draft, (uint32_t)sizeof(draft), req_out);
}

static mos_result_t rf_submit_unterminated_definition(uint32_t* req_out) {
    static mos_intent_t draft;
    memset(&draft, 0, sizeof(draft));
    draft.struct_size = (uint32_t)sizeof(draft);
    draft.version = MOS_INTENT_VERSION;
    draft.action = MOS_INTENT_CREATE_FLASHCARD;
    draft.chapter_index = -1;
    draft.page = -1;
    snprintf(draft.word, sizeof(draft.word), "overlong");
    snprintf(draft.deck, sizeof(draft.deck), "Vocabulary");
    memset(draft.definition, 'd', sizeof(draft.definition));
    if (req_out != NULL) *req_out = 0;
    return mos_intents_submit_native("reader", &draft, (uint32_t)sizeof(draft), req_out);
}

/* --------------------------------------------------------- state machine -- */

enum {
    ST_INIT = 0,
    ST_MAIN_EDITOR,
    ST_MAIN_RESTORED,
    ST_DUP_START,
    ST_DUP_EDITOR,
    ST_DUP_RESTORED,
    ST_RELAUNCH,
    ST_RELAUNCH_HOME,
    ST_RELAUNCH_REVIEW,
    ST_RELAUNCH_ANSWER,
    ST_RELAUNCH_DONE,
    ST_RELAUNCH_AFTER,
    ST_CANCEL_START,
    ST_CANCEL_EDITOR,
    ST_CANCEL_RESTORED,
    ST_BACK_START,
    ST_BACK_EDITOR,
    ST_BACK_RESTORED,
    ST_HOME_START,
    ST_HOME_EDITOR,
    ST_HOME_CHECK,
    ST_SETTINGS_START,
    ST_SETTINGS_EDITOR,
    ST_SETTINGS_CHECK,
    ST_BUSY_START,
    ST_BUSY_CHECK,
    ST_STORAGE_START,
    ST_STORAGE_EDITOR,
    ST_STORAGE_RETRY,
    ST_STORAGE_RESTORED,
    ST_CORRUPT_START,
    ST_CORRUPT_NOTICE,
    ST_CORRUPT_RESTORED,
    ST_DECKLESS_START,
    ST_DECKLESS_EDITOR,
    ST_DECKLESS_RESTORED,
    ST_BOUND319_START,
    ST_BOUND319_EDITOR,
    ST_BOUND319_RESTORED,
    ST_BOUND320_START,
    ST_BOUND320_NOTICE,
    ST_BOUND320_RESTORED,
    ST_RUNTIME_OVERLONG,
    ST_DENIED_START,
    ST_DENIED_EDITOR,
    ST_DENIED_RECOVER,
    ST_DENIED_RESTORED,
    ST_LAUNCH_FAIL_START,
    ST_LAUNCH_FAIL_RESTORED,
    ST_OLD_START,
    ST_OLD_CHECK,
    ST_MISSING_CHECK,
};

static void rf_finish(void) {
    if (s_rf_done) return;
    s_rf_done = true;
    if (!s_rf_failed && s_rf_fail_count == 0) {
        ESP_LOGI(RF_TAG, "operation=reader_flashcards stage=emu_journey result=PASS");
    } else {
        ESP_LOGE(RF_TAG,
                 "operation=reader_flashcards stage=emu_journey result=FAIL failures=%d step=%d",
                 s_rf_fail_count, s_rf_step - 1);
    }
}

static void rf_run_step(int st) {
    switch (st) {
        case ST_INIT: {
            static char marker[64];
            RF_REQUIRE(rf_read_file("/sdcard/metalio/e-ink/.p312-fixture", marker, sizeof(marker)) > 0 &&
                       strcmp(marker, "isolated-reader-flashcards-test-v1\n") == 0,
                       "provisioned isolated SD marker present before fixture mutations");
            mkdir("/sdcard/metalio/e-ink/books", 0777);
            mkdir("/sdcard/metalio/e-ink/user", 0777);
            remove(RF_CARDS_PATH);
            remove(RF_CARDS_TMP);
            rmdir(RF_CARDS_TMP);
            RF_REQUIRE(rf_ensure_fixture_book(), "fixture book written");
            RF_REQUIRE(rf_snapshot_manifest(), "installed manifest snapshot readable");
            bool found = false;
            char version[16] = {0};
            for (int32_t i = 0; i < mos_app_count(); ++i) {
                mos_app_info_t info;
                memset(&info, 0, sizeof(info));
                if (mos_app_info(i, &info) && strcmp(info.id, "flashcards") == 0) {
                    found = true;
                    snprintf(version, sizeof(version), "%s", info.version);
                    break;
                }
            }
            RF_REQUIRE(found, "Flashcards installed from card .mospkg");
            RF_REQUIRE(strcmp(version, "0.3.0") == 0, "installed Flashcards version is 0.3.0");
            const mos_app_record_t* rec = mos_registry_find("flashcards");
            RF_REQUIRE(rec != NULL, "installed app registry record present");
            RF_REQUIRE((rec->intents & mos_intents_action_bit(MOS_INTENT_CREATE_FLASHCARD)) != 0,
                       "installed manifest declares create-flashcard-draft");
            RF_REQUIRE((rec->permissions & MOS_PERM_USER_READ) != 0,
                       "installed manifest declares user-read");
            ESP_LOGI(RF_TAG, "installed app=flashcards version=%s intents=0x%x",
                     version, (unsigned)rec->intents);
            RF_REQUIRE(rf_open_reader_dog(), "Reader ready with selected word dog");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard visible button click");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "native draft queued before dispatch");
            return;
        }
        case ST_MAIN_EDITOR: {
            RF_REQUIRE(rf_app_flashcards_running(), "actual Flashcards app launched foreground");
            RF_REQUIRE(!mos_shell_reader_visible(), "Reader suspended under handler");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "handler holds queued request");
            if (!rf_check_editor_prefilled_initial()) return;
            RF_REQUIRE(rf_set_field(0, "dog edited"), "edit front field");
            snprintf(s_rf_expected_back, sizeof(s_rf_expected_back),
                     "%s\nA loyal companion.", s_rf_seed_def);
            RF_REQUIRE(rf_set_field(1, s_rf_expected_back), "edit multiline back field");
            RF_REQUIRE(rf_set_field(2, "default"), "edit deck field text");
            RF_REQUIRE(rf_click_label("default"), "default deck chip click");
            RF_REQUIRE(rf_editor_fields_match("dog edited", s_rf_expected_back, "default"),
                       "edited fields and default chip applied");
            RF_REQUIRE(rf_click_label("Vocabulary"), "Vocabulary deck chip click");
            RF_REQUIRE(rf_editor_fields_match("dog edited", s_rf_expected_back, "Vocabulary"),
                       "Vocabulary chip applies draft deck");
            RF_REQUIRE(rf_click_label("default"), "default deck chip final selection");
            RF_REQUIRE(rf_editor_fields_match("dog edited", s_rf_expected_back, "default"),
                       "deck field shows default before Save");
            RF_REQUIRE(rf_click_label("Save"), "Save edited flashcard");
            return;
        }
        case ST_MAIN_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_OK, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "handler app closed after Save return");
            RF_REQUIRE(rf_cards_contains("\"f\":\"dog edited\""),
                       "cards.jsonl contains edited front");
            RF_REQUIRE(rf_cards_contains("\"d\":\"default\""),
                       "cards.jsonl contains chosen deck");
            RF_REQUIRE(rf_cards_contains("\\nA loyal companion."),
                       "cards.jsonl stores multiline back escaped");
            RF_REQUIRE(!rf_file_exists(RF_CARDS_TMP), "no cards.jsonl.tmp left after Save");
            RF_REQUIRE(rf_snapshot_cards(), "snapshot deck after main Save");
            ESP_LOGI(RF_TAG, "main Save journey PASS request=%u", (unsigned)s_rf_req_id);
            return;
        }
        case ST_DUP_START: {
            if (!rf_check_reader_restored()) return;
            RF_REQUIRE(rf_click_label("Make flashcard"),
                       "Make flashcard click again from restored popup");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "duplicate draft queued");
            return;
        }
        case ST_DUP_EDITOR: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground for duplicate draft");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "duplicate request active in handler");
            if (!rf_check_editor_prefilled_initial()) return;
            RF_REQUIRE(rf_set_field(0, "dog edited"), "duplicate draft front edited to existing");
            RF_REQUIRE(rf_set_field(1, s_rf_expected_back), "duplicate draft back edited to existing");
            RF_REQUIRE(rf_click_label("default"), "duplicate draft default chip");
            RF_REQUIRE(rf_editor_fields_match("dog edited", s_rf_expected_back, "default"),
                       "duplicate draft matches existing card fields");
            RF_REQUIRE(rf_click_label("Save"), "attempt duplicate Save");
            RF_REQUIRE(rf_has_label_exact("Card already exists"),
                       "duplicate notice title visible");
            RF_REQUIRE(rf_has_label_contains("Card already exists in deck"),
                       "duplicate notice explains deck");
            RF_REQUIRE(rf_has_label_exact("Edit existing"), "Edit existing offered");
            RF_REQUIRE(rf_has_label_exact("Cancel"), "Cancel offered on duplicate notice");
            RF_REQUIRE(!rf_has_label_exact("Save"), "editor hidden behind duplicate notice");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "duplicate attempt does not finish intent");
            RF_REQUIRE(rf_cards_unchanged(), "duplicate attempt leaves deck unchanged");
            RF_REQUIRE(rf_click_label("Cancel"), "Cancel duplicate notice");
            return;
        }
        case ST_DUP_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_CANCELLED, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "handler closed after duplicate Cancel");
            RF_REQUIRE(rf_cards_unchanged(), "duplicate Cancel leaves deck unchanged");
            ESP_LOGI(RF_TAG, "duplicate notice/cancel journey PASS");
            return;
        }
        case ST_RELAUNCH: {
            mos_shell_home();
            RF_REQUIRE(mos_shell_mode() == MOS_UI_HOME, "Home returns to launcher");
            RF_REQUIRE(mos_shell_open_app("flashcards"),
                       "standalone Flashcards relaunch opens");
            return;
        }
        case ST_RELAUNCH_HOME: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards standalone foreground");
            RF_REQUIRE(rf_has_label_exact("Flashcards"), "standalone home title");
            RF_REQUIRE(rf_has_label_exact("0 due"), "standalone home shows 0 due");
            RF_REQUIRE(rf_has_label_exact("1 new"), "standalone home shows captured card new");
            RF_REQUIRE(rf_click_label("Review"), "Review button click after relaunch");
            return;
        }
        case ST_RELAUNCH_REVIEW: {
            RF_REQUIRE(rf_has_label_exact("FRONT"), "review front state");
            RF_REQUIRE(rf_has_label_exact("dog edited"), "captured card front in review queue");
            RF_REQUIRE(rf_has_label_contains("default | new | 1/1"),
                       "review meta shows captured deck and new state");
            RF_REQUIRE(!rf_has_label_exact(s_rf_expected_back),
                       "answer hidden before Show answer");
            RF_REQUIRE(rf_click_label("Show answer"), "Show answer click");
            return;
        }
        case ST_RELAUNCH_ANSWER: {
            RF_REQUIRE(rf_has_label_exact("ANSWER"), "review answer state");
            RF_REQUIRE(rf_has_label_exact(s_rf_expected_back),
                       "captured multiline back shown in review");
            RF_REQUIRE(rf_click_label("Good"), "Good grade click");
            return;
        }
        case ST_RELAUNCH_DONE: {
            RF_REQUIRE(rf_has_label_exact("Done for today"), "review session completes");
            RF_REQUIRE(rf_has_label_exact("DONE"), "review done state");
            RF_REQUIRE(rf_click_label("Back"), "review done Back click");
            return;
        }
        case ST_RELAUNCH_AFTER: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards home after review");
            RF_REQUIRE(rf_has_label_exact("Nothing due"), "graded card due tomorrow");
            RF_REQUIRE(rf_cards_contains("\"iv\":1"), "review grade persisted interval 1");
            RF_REQUIRE(!rf_file_exists(RF_CARDS_TMP), "review left no temp file");
            RF_REQUIRE(rf_snapshot_cards(), "snapshot deck after review");
            mos_shell_home();
            RF_REQUIRE(mos_shell_mode() == MOS_UI_HOME, "return Home after review");
            ESP_LOGI(RF_TAG, "relaunch/review journey PASS");
            return;
        }
        case ST_CANCEL_START: {
            RF_REQUIRE(rf_open_reader_dog(), "Cancel scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Cancel scenario deck snapshot readable");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click for Cancel");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "Cancel draft queued");
            return;
        }
        case ST_CANCEL_EDITOR: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground for Cancel");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "Cancel request active in handler");
            if (!rf_check_editor_prefilled_initial()) return;
            RF_REQUIRE(rf_click_label("Cancel"), "editor Cancel click");
            return;
        }
        case ST_CANCEL_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_CANCELLED, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "handler closed after editor Cancel");
            RF_REQUIRE(rf_cards_unchanged(), "editor Cancel leaves deck unchanged");
            RF_REQUIRE(!rf_file_exists(RF_CARDS_TMP), "editor Cancel wrote no temp file");
            ESP_LOGI(RF_TAG, "editor Cancel journey PASS");
            return;
        }
        case ST_BACK_START: {
            RF_REQUIRE(rf_open_reader_dog(), "Back scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Back scenario deck snapshot readable");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click for Back");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "Back draft queued");
            return;
        }
        case ST_BACK_EDITOR: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground for Back");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "Back request active in handler");
            if (!rf_check_editor_prefilled_initial()) return;
            mos_shell_back();
            return;
        }
        case ST_BACK_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_CANCELLED, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "handler closed after system Back");
            RF_REQUIRE(rf_cards_unchanged(), "system Back leaves deck unchanged");
            ESP_LOGI(RF_TAG, "ordinary handler Back return journey PASS");
            return;
        }
        case ST_HOME_START: {
            RF_REQUIRE(rf_open_reader_dog(), "Home scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Home scenario deck snapshot readable");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click for Home");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "Home-exit draft queued");
            return;
        }
        case ST_HOME_EDITOR: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground before Home");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "Home-exit request active in handler");
            if (!rf_check_editor_prefilled_initial()) return;
            mos_shell_home();
            return;
        }
        case ST_HOME_CHECK: {
            RF_REQUIRE(mos_shell_mode() == MOS_UI_HOME, "explicit Home stays Home");
            RF_REQUIRE(!mos_shell_reader_visible(), "explicit Home does not restore Reader");
            RF_REQUIRE(!s_reading, "Reader is not reading after explicit Home");
            RF_REQUIRE(!s_selection.active && s_sel_layer == NULL,
                       "selection cleared by explicit Home");
            RF_REQUIRE(!s_return_pending && !s_return_valid && !s_return_has_selection,
                       "stale Reader return discarded by explicit Home");
            RF_REQUIRE(mos_intents_active_request_id() == 0,
                       "no orphan intent after explicit Home");
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_CANCELLED, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "handler closed by explicit Home");
            RF_REQUIRE(rf_cards_unchanged(), "explicit Home leaves deck unchanged");
            ESP_LOGI(RF_TAG, "explicit Home cancellation journey PASS");
            return;
        }
        case ST_SETTINGS_START: {
            RF_REQUIRE(rf_open_reader_dog(), "Settings scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Settings scenario deck snapshot readable");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click for Settings");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "Settings-exit draft queued");
            return;
        }
        case ST_SETTINGS_EDITOR: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground before Settings");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "Settings-exit request active in handler");
            if (!rf_check_editor_prefilled_initial()) return;
            mos_shell_show_settings();
            return;
        }
        case ST_SETTINGS_CHECK: {
            RF_REQUIRE(mos_shell_mode() == MOS_UI_SETTINGS, "explicit Settings stays Settings");
            RF_REQUIRE(mos_settings_visible(), "Settings page visible");
            RF_REQUIRE(!mos_shell_reader_visible(), "explicit Settings does not restore Reader");
            RF_REQUIRE(!s_reading && !s_selection.active && s_sel_layer == NULL,
                       "Reader state and selection cleared by Settings");
            RF_REQUIRE(!s_return_pending && !s_return_valid && !s_return_has_selection,
                       "stale Reader return discarded by Settings");
            RF_REQUIRE(mos_intents_active_request_id() == 0,
                       "no orphan intent after Settings");
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_CANCELLED, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "handler closed by explicit Settings");
            RF_REQUIRE(rf_cards_unchanged(), "explicit Settings leaves deck unchanged");
            mos_shell_home();
            RF_REQUIRE(mos_shell_mode() == MOS_UI_HOME, "return Home after Settings");
            ESP_LOGI(RF_TAG, "explicit Settings cancellation journey PASS");
            return;
        }
        case ST_BUSY_START: {
            RF_REQUIRE(rf_open_reader_dog(), "Busy scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Busy scenario deck snapshot readable");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click before busy");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "busy draft queued");
            mos_shell_overlay_show(MOS_SHELL_OVERLAY_INCOMING_CALL, "Test Caller", "+15550100");
            RF_REQUIRE(mos_shell_overlay_captures_input(),
                       "incoming call overlay captures input before dispatch");
            return;
        }
        case ST_BUSY_CHECK: {
            RF_REQUIRE(mos_shell_overlay_captures_input(), "call overlay still active");
            if (!rf_check_reader_restored()) return;
            RF_REQUIRE(mos_intents_active_request_id() == 0,
                       "busy request cleared without navigation");
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_BUSY, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "busy request launched no handler");
            RF_REQUIRE(rf_cards_unchanged(), "busy request leaves deck unchanged");
            mos_shell_overlay_hide();
            RF_REQUIRE(!mos_shell_overlay_captures_input(), "call overlay dismissed");
            ESP_LOGI(RF_TAG, "busy handler journey PASS");
            return;
        }
        case ST_STORAGE_START: {
            RF_REQUIRE(rf_open_reader_dog(), "Storage failure scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Storage failure deck snapshot readable");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click for storage failure");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "storage failure draft queued");
            return;
        }
        case ST_STORAGE_EDITOR: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground for storage failure");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "storage failure request active in handler");
            if (!rf_check_editor_prefilled_initial()) return;
            RF_REQUIRE(rf_set_field(0, "retry card"), "edit front before failed Save");
            RF_REQUIRE(rf_set_field(1, "retry back"), "edit back before failed Save");
            RF_REQUIRE(rf_editor_fields_match("retry card", "retry back", "Vocabulary"),
                       "storage failure draft edited");
            RF_REQUIRE(mkdir(RF_CARDS_TMP, 0777) == 0 && rf_is_dir(RF_CARDS_TMP),
                       "create blocking directory at cards.jsonl.tmp");
            RF_REQUIRE(rf_click_label("Save"), "Save with blocked temp path");
            RF_REQUIRE(rf_app_flashcards_running(), "failed Save keeps handler foreground");
            RF_REQUIRE(rf_editor_fields_match("retry card", "retry back", "Vocabulary"),
                       "failed Save keeps draft editable");
            RF_REQUIRE(rf_has_label_exact("Save") && rf_has_label_exact("Cancel"),
                       "failed Save keeps Save and Cancel controls");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "failed Save does not finish intent");
            RF_REQUIRE(rf_cards_unchanged(), "failed Save preserves existing cards.jsonl");
            return;
        }
        case ST_STORAGE_RETRY: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground for storage retry");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "storage retry request active in handler");
            RF_REQUIRE(rf_editor_fields_match("retry card", "retry back", "Vocabulary"),
                       "draft intact before retry");
            RF_REQUIRE(rmdir(RF_CARDS_TMP) == 0 && !rf_file_exists(RF_CARDS_TMP),
                       "remove blocking temp directory");
            RF_REQUIRE(rf_click_label("Save"), "retry Save click");
            return;
        }
        case ST_STORAGE_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_OK, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "handler closed after retry Save");
            RF_REQUIRE(rf_cards_contains("\"f\":\"retry card\""), "retry card persisted");
            RF_REQUIRE(rf_cards_contains("\"f\":\"dog edited\""),
                       "previous card preserved across failed Save");
            RF_REQUIRE(!rf_file_exists(RF_CARDS_TMP), "retry leaves no temp file");
            RF_REQUIRE(rf_snapshot_cards(), "snapshot deck after storage retry");
            ESP_LOGI(RF_TAG, "storage failure rollback/retry journey PASS");
            return;
        }
        case ST_CORRUPT_START: {
            RF_REQUIRE(rf_open_reader_dog(), "Corrupt deck scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "snapshot valid deck before corruption");
            RF_REQUIRE(rf_write_file(RF_CARDS_PATH, kRfCorruptDeck), "write corrupt deck fixture");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click with corrupt deck");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "corrupt-deck draft queued");
            return;
        }
        case ST_CORRUPT_NOTICE: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground for corrupt deck");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "corrupt-deck request active until Cancel");
            RF_REQUIRE(rf_has_label_exact("Cannot add card"),
                       "corrupt deck error notice title");
            RF_REQUIRE(rf_has_label_contains("Card storage is damaged."),
                       "corrupt deck explicit error text");
            RF_REQUIRE(!rf_has_label_exact("Save"), "corrupt deck notice hides Save");
            RF_REQUIRE(rf_has_label_exact("Cancel"), "corrupt deck notice offers Cancel");
            RF_REQUIRE(rf_cards_equals(kRfCorruptDeck),
                       "corrupt deck bytes preserved before Cancel");
            RF_REQUIRE(rf_click_label("Cancel"), "Cancel corrupt deck notice");
            return;
        }
        case ST_CORRUPT_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_CANCELLED, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "corrupt-deck handler closed");
            RF_REQUIRE(rf_cards_equals(kRfCorruptDeck),
                       "corrupt deck bytes preserved after Cancel");
            RF_REQUIRE(rf_restore_cards_snapshot(), "restore valid deck fixture");
            ESP_LOGI(RF_TAG, "corrupt storage refusal journey PASS");
            return;
        }
        case ST_DECKLESS_START: {
            uint32_t req = 0;
            RF_REQUIRE(rf_open_reader_dog(), "Blank-deck scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Blank-deck deck snapshot readable");
            const mos_result_t rc = rf_submit_parts("deckless", "no deck supplied", "", &req);
            RF_REQUIRE(rc == MOS_OK && req != 0, "blank-deck native draft queued");
            s_rf_req_id = req;
            return;
        }
        case ST_DECKLESS_EDITOR: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground for blank deck");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "blank-deck request active in handler");
            RF_REQUIRE(rf_editor_fields_match("deckless", "no deck supplied", ""),
                       "blank-deck draft prefilled with empty deck field");
            RF_REQUIRE(rf_has_label_exact("default"), "default chip offered for blank deck");
            RF_REQUIRE(rf_click_label("Save"), "Save blank-deck draft");
            return;
        }
        case ST_DECKLESS_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_OK, s_rf_req_id)) return;
            RF_REQUIRE(rf_cards_contains("\"f\":\"deckless\""), "blank-deck card saved");
            RF_REQUIRE(rf_cards_contains("\"d\":\"default\""),
                       "empty suggested deck stored as default");
            RF_REQUIRE(rf_snapshot_cards(), "snapshot deck after blank-deck save");
            ESP_LOGI(RF_TAG, "missing deck default journey PASS");
            return;
        }
        case ST_BOUND319_START: {
            uint32_t req = 0;
            RF_REQUIRE(rf_open_reader_dog(), "Boundary 319 Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Boundary 319 deck snapshot readable");
            memset(s_rf_bound_def, 'd', 319);
            s_rf_bound_def[319] = '\0';
            const mos_result_t rc = rf_submit_parts("boundary19", s_rf_bound_def,
                                                    "Vocabulary", &req);
            RF_REQUIRE(rc == MOS_OK && req != 0, "319-byte definition queued");
            s_rf_req_id = req;
            return;
        }
        case ST_BOUND319_EDITOR: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground for 319-byte back");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "319-byte request active in handler");
            RF_REQUIRE(rf_editor_fields_match("boundary19", s_rf_bound_def, "Vocabulary"),
                       "319-byte back prefilled verbatim without truncation");
            RF_REQUIRE(rf_click_label("Save"), "Save 319-byte card");
            return;
        }
        case ST_BOUND319_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_OK, s_rf_req_id)) return;
            RF_REQUIRE(rf_cards_contains("\"f\":\"boundary19\""), "319-byte card saved");
            RF_REQUIRE(rf_cards_contains(s_rf_bound_def), "319-byte back persisted verbatim");
            RF_REQUIRE(rf_snapshot_cards(), "snapshot deck after boundary 319 Save");
            ESP_LOGI(RF_TAG, "boundary back 319 accepted journey PASS");
            return;
        }
        case ST_BOUND320_START: {
            uint32_t req = 0;
            RF_REQUIRE(rf_open_reader_dog(), "Boundary 320 Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Boundary 320 deck snapshot readable");
            memset(s_rf_bound_def, 'd', 320);
            s_rf_bound_def[320] = '\0';
            const mos_result_t rc = rf_submit_parts("boundary20", s_rf_bound_def,
                                                    "Vocabulary", &req);
            RF_REQUIRE(rc == MOS_OK && req != 0, "320-byte definition queued at runtime");
            s_rf_req_id = req;
            return;
        }
        case ST_BOUND320_NOTICE: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground for 320-byte back");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "320-byte request active until Cancel");
            RF_REQUIRE(rf_has_label_exact("Cannot add card"),
                       "320-byte draft error notice shown");
            RF_REQUIRE(rf_has_label_contains("too long"),
                       "320-byte draft explicit too-long error");
            RF_REQUIRE(!rf_has_label_exact("Save"), "320-byte draft hides Save");
            RF_REQUIRE(rf_has_label_exact("Cancel"), "320-byte draft offers Cancel");
            RF_REQUIRE(rf_cards_unchanged(), "320-byte draft not silently saved");
            RF_REQUIRE(rf_click_label("Cancel"), "Cancel 320-byte draft notice");
            return;
        }
        case ST_BOUND320_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_CANCELLED, s_rf_req_id)) return;
            RF_REQUIRE(rf_cards_unchanged(), "320-byte draft leaves deck unchanged");
            ESP_LOGI(RF_TAG, "boundary back 320 rejected explicitly journey PASS");
            return;
        }
        case ST_RUNTIME_OVERLONG: {
            uint32_t req = 123;
            const mos_result_t rc = rf_submit_unterminated_definition(&req);
            RF_REQUIRE(rc == MOS_ERR_INVALID && req == 0,
                       "unterminated 513-byte definition rejected by runtime");
            RF_REQUIRE(mos_intents_active_request_id() == 0,
                       "rejected overlong draft queues nothing");
            if (!rf_check_reader_restored()) return;
            RF_REQUIRE(rf_cards_unchanged(), "rejected overlong draft leaves deck unchanged");
            ESP_LOGI(RF_TAG, "runtime overlimit rejected journey PASS");
            return;
        }
        case ST_DENIED_START: {
            RF_REQUIRE(rf_open_reader_dog(), "Denied-finish scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Denied-finish deck snapshot readable");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click for denied finish");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "denied-finish draft queued");
            return;
        }
        case ST_DENIED_EDITOR: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground for denied finish");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "denied-finish request active in handler");
            if (!rf_check_editor_prefilled_initial()) return;
            RF_REQUIRE(rf_manifest_old(),
                       "registry suppresses handler declaration while capture open");
            RF_REQUIRE(rf_click_label("Save"), "Save with handler finish denied");
            RF_REQUIRE(rf_app_flashcards_running(), "denied finish leaves usable app");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "denied finish leaves request with handler");
            RF_REQUIRE(rf_check_pending(s_rf_req_id),
                       "intent status remains PENDING after denied finish");
            RF_REQUIRE(rf_cards_contains("\"f\":\"dog\""),
                       "card durably saved before denied finish");
            RF_REQUIRE(rf_has_label_exact("Flashcards"),
                       "app shows standalone home after denied finish");
            RF_REQUIRE(!rf_has_label_exact("Save"), "editor closed after denied finish");
            return;
        }
        case ST_DENIED_RECOVER: {
            RF_REQUIRE(rf_app_flashcards_running(), "Flashcards foreground before recovery Back");
            RF_REQUIRE(mos_intents_active_request_id() == s_rf_req_id,
                       "denied request active before recovery Back");
            RF_REQUIRE(rf_check_pending(s_rf_req_id),
                       "denied request still pending before recovery Back");
            mos_shell_back();
            return;
        }
        case ST_DENIED_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_CANCELLED, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "denied handler closed after Back");
            RF_REQUIRE(rf_manifest_restore(), "restore original handler manifest");
            RF_REQUIRE(rf_restore_cards_snapshot(), "restore deck snapshot after denied Save");
            ESP_LOGI(RF_TAG, "denied handler finish recovery journey PASS");
            return;
        }
        case ST_LAUNCH_FAIL_START: {
            RF_REQUIRE(rf_open_reader_dog(), "Launch-failure scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Launch-failure deck snapshot readable");
            RF_REQUIRE(rf_hide_elf(true), "hide installed app ELF to force launch failure");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click before failed launch");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "launch-failure draft queued");
            return;
        }
        case ST_LAUNCH_FAIL_RESTORED: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_FAILED, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "no handler running after failed launch");
            RF_REQUIRE(rf_cards_unchanged(), "failed launch leaves deck unchanged");
            RF_REQUIRE(rf_hide_elf(false), "restore installed app ELF after failure check");
            ESP_LOGI(RF_TAG, "failed handler launch return journey PASS");
            return;
        }
        case ST_OLD_START: {
            RF_REQUIRE(rf_open_reader_dog(), "Old-handler scenario Reader ready with dog");
            RF_REQUIRE(rf_snapshot_cards(), "Old-handler deck snapshot readable");
            RF_REQUIRE(rf_manifest_old(),
                       "old manifest without intents declaration installed in registry");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click with old handler");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0, "old-handler draft queued");
            return;
        }
        case ST_OLD_CHECK: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_UNAVAILABLE, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "old handler launched nothing");
            RF_REQUIRE(rf_cards_unchanged(), "old handler leaves deck unchanged");
            ESP_LOGI(RF_TAG, "old handler unavailable journey PASS");
            RF_REQUIRE(rf_manifest_restore(), "restore handler manifest after old check");
            const uint32_t previous_req = s_rf_req_id;
            RF_REQUIRE(mos_app_remove("flashcards", true) == MOS_OK,
                       "remove installed Flashcards app for missing-handler check");
            RF_REQUIRE(mos_registry_find("flashcards") == NULL,
                       "missing handler absent from registry");
            RF_REQUIRE(rf_click_label("Make flashcard"), "Make flashcard click with missing handler");
            s_rf_req_id = mos_intents_active_request_id();
            RF_REQUIRE(s_rf_req_id != 0 && s_rf_req_id != previous_req,
                       "missing-handler draft queued with fresh request id");
            return;
        }
        case ST_MISSING_CHECK: {
            if (!rf_check_reader_restored()) return;
            if (!rf_check_outcome(MOS_INTENT_OUTCOME_UNAVAILABLE, s_rf_req_id)) return;
            RF_REQUIRE(mos_app_running_id() == NULL, "missing handler launched nothing");
            RF_REQUIRE(rf_cards_unchanged(), "missing handler leaves deck unchanged");
            ESP_LOGI(RF_TAG, "missing handler unavailable journey PASS");
            rf_finish();
            return;
        }
        default:
            rf_finish();
            return;
    }
}

void mos_shell_reader_flashcards_autotest(void) {
    if (s_rf_done) return;
    if (!s_rf_started) {
        if (lv_tick_get() < 12000) return;
        s_rf_started = true;
        s_rf_last_tick = lv_tick_get();
        ESP_LOGI(RF_TAG, "start tick=%u", (unsigned)lv_tick_get());
    }
    if (lv_tick_elaps(s_rf_last_tick) < RF_STEP_MS) return;
    s_rf_last_tick = lv_tick_get();
    if (s_rf_failed) {
        rf_finish();
        return;
    }
    const int st = s_rf_step++;
    rf_run_step(st);
    if (s_rf_failed && !s_rf_done) {
        rf_finish();
    }
}
#endif
