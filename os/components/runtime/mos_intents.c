/* Runtime-owned typed public intent store/state machine (P1-05).
 *
 * No LVGL, app callbacks or caller pointers are retained. One bounded request
 * is in flight at a time: IDLE -> QUEUED (submit) -> ROUTING (UI-pump dispatch)
 * -> HANDLER (launched/acknowledged) -> DONE (terminal outcome; active cleared).
 * A monotonically increasing request id guards every stale take/finish/status.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "mos_intents.h"
#include "mos_rt.h"
#include "mos_placement.h"

typedef enum {
    PHASE_IDLE = 0,
    PHASE_QUEUED = 1,
    PHASE_ROUTING = 2,
    PHASE_HANDLER = 3,
} intent_phase_t;

typedef struct {
    bool active;
    intent_phase_t phase;
    uint32_t request_id;
    uint32_t action;
    char source_id[MOS_INTENT_APP_ID_MAX + 1];
    char target_id[MOS_INTENT_APP_ID_MAX + 1];
    bool native_target;
    mos_intent_t intent;
} active_request_t;

typedef struct {
    bool valid;
    uint32_t request_id;
    uint32_t action;
    uint32_t outcome;
    char source_id[MOS_INTENT_APP_ID_MAX + 1];
    char target_id[MOS_INTENT_APP_ID_MAX + 1];
    bool native_target;
} last_result_t;

static SemaphoreHandle_t s_lock;
static MOS_PSRAM_BSS active_request_t s_active;
static last_result_t s_last;
static uint32_t s_next_id;

/* --------------------------------------------------------------- locking */

bool mos_intents_init(void) {
    if (s_lock != NULL) return true;
    s_lock = xSemaphoreCreateMutex();
    if (s_lock != NULL) {
        memset(&s_active, 0, sizeof(s_active));
        memset(&s_last, 0, sizeof(s_last));
        s_next_id = 0;
    }
    return s_lock != NULL;
}

bool mos_intents_ready(void) { return s_lock != NULL; }

static bool lock_intents(void) {
    return s_lock != NULL && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE;
}

static void unlock_intents(void) {
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

void mos_intents_reset(void) {
    if (!lock_intents()) return;
    memset(&s_active, 0, sizeof(s_active));
    memset(&s_last, 0, sizeof(s_last));
    s_next_id = 0;
    unlock_intents();
}

static uint32_t next_request_id_locked(void) {
    const uint32_t previous = s_last.valid ? s_last.request_id : 0;
    for (int i = 0; i < 8; ++i) {
        ++s_next_id;
        if (s_next_id == 0) continue;
        if (s_next_id == previous) continue;
        return s_next_id;
    }
    s_next_id = previous + 1;
    if (s_next_id == 0) s_next_id = 1;
    return s_next_id;
}

/* ----------------------------------------------------------- validation */

static bool bounded_cstr(const char* text, size_t cap, size_t* len_out) {
    if (text == NULL || cap == 0) return false;
    size_t i = 0;
    while (i < cap && text[i] != '\0') ++i;
    if (i >= cap) return false;
    if (len_out != NULL) *len_out = i;
    return true;
}

/* Strict UTF-8 (no overlong, no surrogates, no >U+10FFFF); reject C0/DEL
 * controls except tab/newline when allow_newlines is set. */
static bool utf8_valid(const char* text, size_t len, bool allow_newlines) {
    const unsigned char* p = (const unsigned char*)text;
    size_t i = 0;
    while (i < len) {
        const unsigned char c = p[i];
        if (c < 0x80) {
            if (c < 0x20) {
                if (!(allow_newlines && (c == '\t' || c == '\n'))) return false;
            } else if (c == 0x7F) {
                return false;
            }
            ++i;
            continue;
        }
        size_t extra = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) {
            extra = 1;
        } else if (c == 0xE0) {
            extra = 2; lo = 0xA0;
        } else if (c >= 0xE1 && c <= 0xEC) {
            extra = 2;
        } else if (c == 0xED) {
            extra = 2; hi = 0x9F;
        } else if (c >= 0xEE && c <= 0xEF) {
            extra = 2;
        } else if (c == 0xF0) {
            extra = 3; lo = 0x90;
        } else if (c >= 0xF1 && c <= 0xF3) {
            extra = 3;
        } else if (c == 0xF4) {
            extra = 3; hi = 0x8F;
        } else {
            return false;
        }
        if (i + extra >= len) return false;
        const unsigned char c1 = p[i + 1];
        if (c1 < lo || c1 > hi) return false;
        for (size_t k = 2; k <= extra; ++k) {
            const unsigned char ck = p[i + k];
            if (ck < 0x80 || ck > 0xBF) return false;
        }
        i += extra + 1;
    }
    return true;
}

static bool text_field(const char* text, size_t cap, bool required,
                       bool allow_newlines, size_t* len_out) {
    size_t len = 0;
    if (!bounded_cstr(text, cap, &len)) return false;
    if (required && len == 0) return false;
    if (len > 0 && !utf8_valid(text, len, allow_newlines)) return false;
    if (len_out != NULL) *len_out = len;
    return true;
}

static bool date_valid(const char* date) {
    size_t len = 0;
    if (!bounded_cstr(date, MOS_INTENT_DATE_MAX + 1, &len) || len != 10) return false;
    for (int i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) {
            if (date[i] != '-') return false;
        } else if (date[i] < '0' || date[i] > '9') {
            return false;
        }
    }
    const int year = (date[0] - '0') * 1000 + (date[1] - '0') * 100 +
                     (date[2] - '0') * 10 + (date[3] - '0');
    const int month = (date[5] - '0') * 10 + (date[6] - '0');
    const int day = (date[8] - '0') * 10 + (date[9] - '0');
    if (year < 1 || month < 1 || month > 12 || day < 1) return false;
    static const int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max_day = kDays[month - 1];
    if (month == 2) {
        const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
        if (leap) max_day = 29;
    }
    return day <= max_day;
}

static bool phone_valid(const char* number) {
    size_t len = 0;
    if (!bounded_cstr(number, MOS_INTENT_PHONE_MAX + 1, &len)) return false;
    if (len < 3 || len > MOS_INTENT_PHONE_MAX) return false;
    size_t i = 0;
    if (number[0] == '+') {
        ++i;
        if (i >= len) return false;
    }
    int digits = 0;
    for (; i < len; ++i) {
        if (number[i] < '0' || number[i] > '9') return false;
        ++digits;
    }
    return digits >= 3 && digits <= 20;
}

/* Canonical shared notebook path: user/notes/...md with a non-empty .md leaf.
 * Nested folders are allowed; other user/ paths are not notebook edits. */
static bool notebook_note_path_valid(const char* path) {
    static const char kPrefix[] = "user/notes/";
    const size_t prefix_len = sizeof(kPrefix) - 1;
    if (path == NULL || strncmp(path, kPrefix, prefix_len) != 0) return false;
    const size_t len = strlen(path);
    if (len <= prefix_len + 3) return false; /* at least one name char + ".md" */
    if (strcmp(path + len - 3, ".md") != 0) return false;
    const char* leaf = strrchr(path, '/');
    if (leaf == NULL) return false;
    return strlen(leaf + 1) > 3;
}

static bool book_id_valid(const char* id, size_t len) {
    if (id == NULL || len == 0 || len > MOS_READING_CONTEXT_BOOK_ID_MAX) return false;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)id[i];
        const bool lower = c >= 'a' && c <= 'z';
        const bool digit = c >= '0' && c <= '9';
        if (i == 0) {
            if (!lower && !digit) return false;
        } else if (!lower && !digit && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

static mos_result_t validate_source(const mos_reading_context_t* src) {
    if (src == NULL) return MOS_ERR_INVALID;
    if (src->version != MOS_READING_CONTEXT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (src->struct_size != (uint32_t)sizeof(mos_reading_context_t)) return MOS_ERR_INVALID;
    const uint32_t known_flags = MOS_READING_CTX_ACTIVE | MOS_READING_CTX_HAS_BOOK_ID |
                                 MOS_READING_CTX_HAS_CHAPTER | MOS_READING_CTX_HAS_PAGE |
                                 MOS_READING_CTX_HAS_PERCENT | MOS_READING_CTX_HAS_QUOTE |
                                 MOS_READING_CTX_HAS_OFFSET | MOS_READING_CTX_TRUNCATED;
    if ((src->flags & ~known_flags) != 0 || src->reserved != 0) return MOS_ERR_INVALID;
    if (!text_field(src->book_id, sizeof(src->book_id), false, false, NULL) ||
        !text_field(src->title, sizeof(src->title), false, false, NULL) ||
        !text_field(src->author, sizeof(src->author), false, false, NULL) ||
        !text_field(src->chapter_title, sizeof(src->chapter_title), false, false, NULL) ||
        !text_field(src->quote, sizeof(src->quote), false, true, NULL)) {
        return MOS_ERR_INVALID;
    }
    if (src->chapter_index < -1 || src->page < -1 ||
        src->percent_x10 < -1 || src->percent_x10 > 1000 || src->offset < -1) {
        return MOS_ERR_INVALID;
    }
    if (src->flags & MOS_READING_CTX_HAS_BOOK_ID) {
        size_t id_len = 0;
        bounded_cstr(src->book_id, sizeof(src->book_id), &id_len);
        if (!book_id_valid(src->book_id, id_len)) return MOS_ERR_INVALID;
    }
    if (src->flags & MOS_READING_CTX_HAS_CHAPTER) {
        if (src->chapter_index < 0) return MOS_ERR_INVALID;
    }
    if (src->flags & MOS_READING_CTX_HAS_PAGE) {
        if (src->page < 1) return MOS_ERR_INVALID;
    }
    if (src->flags & MOS_READING_CTX_HAS_PERCENT) {
        if (src->percent_x10 < 0 || src->percent_x10 > 1000) return MOS_ERR_INVALID;
    }
    if (src->flags & MOS_READING_CTX_HAS_OFFSET) {
        if (src->offset < 0) return MOS_ERR_INVALID;
    }
    if (src->flags & MOS_READING_CTX_HAS_QUOTE) {
        if (src->quote[0] == '\0') return MOS_ERR_INVALID;
    }
    if (src->flags & MOS_READING_CTX_ACTIVE) {
        /* Unknown values are -1/empty and never fabricated; tolerate a fully
         * populated or partial active snapshot, but reject quote without flag
         * or contradictory numeric sentinels via the checks above. */
        if (src->book_id[0] == '\0' && (src->flags & MOS_READING_CTX_HAS_BOOK_ID)) {
            return MOS_ERR_INVALID;
        }
    }
    return MOS_OK;
}

bool mos_intents_outcome_terminal(uint32_t outcome) {
    return outcome >= MOS_INTENT_OUTCOME_OK && outcome <= MOS_INTENT_OUTCOME_FAILED;
}

mos_result_t mos_intents_validate(const mos_intent_t* intent, uint32_t intent_size) {
    if (intent == NULL || intent_size < (uint32_t)sizeof(mos_intent_t)) {
        return MOS_ERR_INVALID;
    }
    if (intent->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (intent->struct_size != (uint32_t)sizeof(mos_intent_t) ||
        intent_size != (uint32_t)sizeof(mos_intent_t)) {
        return MOS_ERR_INVALID;
    }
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
    /* Handoff flags belong only to the fixed-owner Notes edit actions; callers
     * cannot bolt them onto an old action. */
    if ((intent->flags & MOS_INTENT_FLAG_CREATE_NEW) != 0 &&
        intent->action != MOS_INTENT_EDIT_NOTE) {
        return MOS_ERR_INVALID;
    }
    if ((intent->flags & MOS_INTENT_FLAG_RETURN_TO_ORIGIN) != 0 &&
        intent->action != MOS_INTENT_EDIT_NOTE &&
        intent->action != MOS_INTENT_EDIT_DAILY_NOTE) {
        return MOS_ERR_INVALID;
    }

    /* Every fixed array must be NUL-terminated inside its cap and valid UTF-8
     * (empty strings are fine for unused fields). No copy ever truncates. */
    if (!text_field(intent->date, sizeof(intent->date), false, false, NULL) ||
        !text_field(intent->path, sizeof(intent->path), false, false, NULL) ||
        !text_field(intent->word, sizeof(intent->word), false, false, NULL) ||
        !text_field(intent->definition, sizeof(intent->definition), false, true, NULL) ||
        !text_field(intent->deck, sizeof(intent->deck), false, false, NULL) ||
        !text_field(intent->number, sizeof(intent->number), false, false, NULL) ||
        !text_field(intent->quote, sizeof(intent->quote), false, true, NULL)) {
        return MOS_ERR_INVALID;
    }

    if (intent->flags & MOS_INTENT_FLAG_HAS_SOURCE) {
        const mos_result_t src_rc = validate_source(&intent->source);
        if (src_rc != MOS_OK) return src_rc;
    }

    char resolved[512];
    switch (intent->action) {
        case MOS_INTENT_OPEN_DAILY_NOTE:
            if (!date_valid(intent->date)) return MOS_ERR_INVALID;
            break;
        case MOS_INTENT_OPEN_PATH:
        case MOS_INTENT_ATTACH_VOICE_NOTE:
        case MOS_INTENT_OPEN_FILE:
            if (intent->path[0] == '\0' ||
                !mos_path_user_resolve(resolved, sizeof(resolved), intent->path, false)) {
                return MOS_ERR_INVALID;
            }
            break;
        case MOS_INTENT_OPEN_BOOK:
            if (intent->path[0] == '\0' ||
                !mos_path_user_resolve(resolved, sizeof(resolved), intent->path, false)) {
                return MOS_ERR_INVALID;
            }
            if (intent->chapter_index < -1) return MOS_ERR_INVALID;
            break;
        case MOS_INTENT_LOOKUP_WORD:
            if (intent->word[0] == '\0') return MOS_ERR_INVALID;
            break;
        case MOS_INTENT_CREATE_FLASHCARD:
            if (intent->word[0] == '\0' || intent->definition[0] == '\0') {
                return MOS_ERR_INVALID;
            }
            break;
        case MOS_INTENT_DIAL:
        case MOS_INTENT_OPEN_SMS_THREAD:
            if (!phone_valid(intent->number)) return MOS_ERR_INVALID;
            break;
        case MOS_INTENT_EDIT_NOTE:
            if (intent->path[0] == '\0' ||
                !mos_path_user_resolve(resolved, sizeof(resolved), intent->path, false) ||
                !notebook_note_path_valid(intent->path)) {
                return MOS_ERR_INVALID;
            }
            break;
        case MOS_INTENT_EDIT_DAILY_NOTE:
            if (!date_valid(intent->date)) return MOS_ERR_INVALID;
            break;
        default:
            return MOS_ERR_UNSUPPORTED;
    }
    return MOS_OK;
}

/* ------------------------------------------------------ routes/permissions */

typedef enum { PERM_NONE = 0, PERM_READ, PERM_WRITE } perm_need_t;

typedef struct {
    uint32_t action;
    const char* name;
    const char* owner_id;
    bool native;
    perm_need_t source_need;
    perm_need_t handler_need;
} route_info_t;

static const route_info_t kRoutes[] = {
    {MOS_INTENT_OPEN_DAILY_NOTE, "open-daily-note", "notes", false, PERM_WRITE, PERM_WRITE},
    {MOS_INTENT_OPEN_PATH, "open-path", "notes", false, PERM_READ, PERM_READ},
    {MOS_INTENT_OPEN_BOOK, "open-book", "reader", true, PERM_READ, PERM_NONE},
    {MOS_INTENT_ATTACH_VOICE_NOTE, "attach-voice-note", "voicenotes", false, PERM_WRITE, PERM_WRITE},
    {MOS_INTENT_LOOKUP_WORD, "lookup-word", "dictionary", false, PERM_NONE, PERM_NONE},
    {MOS_INTENT_CREATE_FLASHCARD, "create-flashcard-draft", "flashcards", false, PERM_READ, PERM_NONE},
    {MOS_INTENT_OPEN_FILE, "open-file", "files", false, PERM_READ, PERM_READ},
    {MOS_INTENT_DIAL, "dial", "phone", false, PERM_NONE, PERM_NONE},
    {MOS_INTENT_OPEN_SMS_THREAD, "open-sms-thread", "messages", false, PERM_NONE, PERM_NONE},
    /* Notebook handoff (P1-05b): Notes owns all writes, so both the requesting
     * editor (e.g. Vault) and the Notes handler need user-write. */
    {MOS_INTENT_EDIT_NOTE, "edit-note", "notes", false, PERM_WRITE, PERM_WRITE},
    {MOS_INTENT_EDIT_DAILY_NOTE, "edit-daily-note", "notes", false, PERM_WRITE, PERM_WRITE},
};

static const route_info_t* route_for(uint32_t action) {
    for (size_t i = 0; i < sizeof(kRoutes) / sizeof(kRoutes[0]); ++i) {
        if (kRoutes[i].action == action) return &kRoutes[i];
    }
    return NULL;
}

const char* mos_intents_action_name(uint32_t action) {
    const route_info_t* route = route_for(action);
    return route != NULL ? route->name : "";
}

bool mos_intents_action_from_name(const char* name, uint32_t* action_out) {
    if (name == NULL) return false;
    for (size_t i = 0; i < sizeof(kRoutes) / sizeof(kRoutes[0]); ++i) {
        if (strcmp(name, kRoutes[i].name) == 0) {
            if (action_out != NULL) *action_out = kRoutes[i].action;
            return true;
        }
    }
    return false;
}

uint32_t mos_intents_action_bit(uint32_t action) {
    if (action < MOS_INTENT_OPEN_DAILY_NOTE || action > MOS_INTENT_EDIT_DAILY_NOTE) return 0;
    return 1u << (action - 1u);
}

bool mos_intents_fixed_owner(uint32_t action, const char** owner_id, bool* native) {
    const route_info_t* route = route_for(action);
    if (route == NULL) return false;
    if (owner_id != NULL) *owner_id = route->owner_id;
    if (native != NULL) *native = route->native;
    return true;
}

static bool need_allowed(perm_need_t need, uint32_t permissions) {
    if (need == PERM_NONE) return true;
    return mos_user_access(permissions, need == PERM_WRITE);
}

bool mos_intents_source_permitted(uint32_t action, uint32_t permissions) {
    const route_info_t* route = route_for(action);
    return route != NULL && need_allowed(route->source_need, permissions);
}

bool mos_intents_handler_permitted(uint32_t action, uint32_t permissions) {
    const route_info_t* route = route_for(action);
    return route != NULL && need_allowed(route->handler_need, permissions);
}

const char* mos_intents_fallback_text(uint32_t action, uint32_t outcome) {
    switch (outcome) {
        case MOS_INTENT_OUTCOME_OK: return "Done";
        case MOS_INTENT_OUTCOME_BUSY: return "Busy or call in progress";
        case MOS_INTENT_OUTCOME_INVALID: return "Invalid request";
        case MOS_INTENT_OUTCOME_DENIED: return "Permission denied";
        case MOS_INTENT_OUTCOME_UNSUPPORTED: return "Action not supported";
        case MOS_INTENT_OUTCOME_CANCELLED: return "Cancelled";
        case MOS_INTENT_OUTCOME_FAILED: return "Could not open handler";
        case MOS_INTENT_OUTCOME_UNAVAILABLE:
            switch (action) {
                case MOS_INTENT_OPEN_DAILY_NOTE:
                case MOS_INTENT_OPEN_PATH:
                case MOS_INTENT_EDIT_NOTE:
                case MOS_INTENT_EDIT_DAILY_NOTE: return "Notes is not installed";
                case MOS_INTENT_OPEN_BOOK: return "Reader unavailable";
                case MOS_INTENT_ATTACH_VOICE_NOTE: return "Voice Notes is not installed";
                case MOS_INTENT_LOOKUP_WORD: return "Dictionary is not installed";
                case MOS_INTENT_CREATE_FLASHCARD: return "Flashcards is not installed";
                case MOS_INTENT_OPEN_FILE: return "Files is not installed";
                case MOS_INTENT_DIAL: return "Phone is not installed";
                case MOS_INTENT_OPEN_SMS_THREAD: return "Messages is not installed";
                default: return "Handler unavailable";
            }
        default: return "Handler unavailable";
    }
}

bool mos_intents_resolve_user_path(const char* public_path, char* absolute_out,
                                   size_t cap) {
    if (public_path == NULL || absolute_out == NULL || cap == 0) return false;
    return mos_path_user_resolve(absolute_out, cap, public_path, false);
}

/* ----------------------------------------------------------- result build */

static mos_result_t validate_result_out(mos_intent_result_t* out, uint32_t out_size) {
    if (out == NULL || out_size < (uint32_t)sizeof(mos_intent_result_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_intent_result_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    return MOS_OK;
}

static mos_result_t validate_intent_out(mos_intent_t* out, uint32_t out_size) {
    if (out == NULL || out_size < (uint32_t)sizeof(mos_intent_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_INTENT_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_intent_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    return MOS_OK;
}

static void fill_result(mos_intent_result_t* out, uint32_t request_id, uint32_t action,
                        uint32_t state, uint32_t outcome) {
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_INTENT_VERSION;
    out->request_id = request_id;
    out->action = action;
    out->state = state;
    out->outcome = outcome;
    const char* detail = state == MOS_INTENT_STATE_PENDING ? "pending"
                         : state == MOS_INTENT_STATE_IDLE ? "idle"
                         : mos_intents_fallback_text(action, outcome);
    snprintf(out->detail, sizeof(out->detail), "%s", detail != NULL ? detail : "");
}

/* Lock held: copy active to last and clear active -> no orphan request. */
static void finish_locked(uint32_t outcome) {
    memset(&s_last, 0, sizeof(s_last));
    s_last.valid = true;
    s_last.request_id = s_active.request_id;
    s_last.action = s_active.action;
    s_last.outcome = outcome;
    snprintf(s_last.source_id, sizeof(s_last.source_id), "%s", s_active.source_id);
    snprintf(s_last.target_id, sizeof(s_last.target_id), "%s", s_active.target_id);
    s_last.native_target = s_active.native_target;
    memset(&s_active, 0, sizeof(s_active));
}

/* ---------------------------------------------------------------- submit */

static mos_result_t submit_locked(const char* source_id, uint32_t permissions,
                                  bool app_source, const mos_intent_t* intent,
                                  uint32_t intent_size, uint32_t* request_id_out) {
    if (request_id_out == NULL) return MOS_ERR_INVALID;
    if (s_active.active) {
        RT_LOGE("operation=intent stage=submit result=busy request=%u",
                (unsigned)s_active.request_id);
        return MOS_ERR_BUSY;
    }
    const mos_result_t rc = mos_intents_validate(intent, intent_size);
    if (rc != MOS_OK) return rc;
    if (source_id == NULL || source_id[0] == '\0' || !mos_app_id_valid(source_id)) {
        return MOS_ERR_INVALID;
    }
    if (app_source && !mos_intents_source_permitted(intent->action, permissions)) {
        RT_LOGE("operation=intent stage=permission result=denied action=%u",
                (unsigned)intent->action);
        return MOS_ERR_DENIED;
    }
    /* The notebook handoff is an app-to-app contract (source identity returns
     * in the shell). The native Reader seam keeps its existing actions only. */
    if (!app_source &&
        (intent->action == MOS_INTENT_EDIT_NOTE ||
         intent->action == MOS_INTENT_EDIT_DAILY_NOTE ||
         (intent->flags & (MOS_INTENT_FLAG_CREATE_NEW |
                           MOS_INTENT_FLAG_RETURN_TO_ORIGIN)) != 0)) {
        return MOS_ERR_UNSUPPORTED;
    }
    memset(&s_active, 0, sizeof(s_active));
    s_active.active = true;
    s_active.phase = PHASE_QUEUED;
    s_active.request_id = next_request_id_locked();
    s_active.action = intent->action;
    snprintf(s_active.source_id, sizeof(s_active.source_id), "%s", source_id);
    s_active.intent = *intent;
    s_active.intent.struct_size = (uint32_t)sizeof(mos_intent_t);
    s_active.intent.version = MOS_INTENT_VERSION;
    s_last.valid = false;
    *request_id_out = s_active.request_id;
    RT_LOGI("operation=intent stage=submit source=%s action=%u request=%u result=queued",
            source_id, (unsigned)intent->action, (unsigned)s_active.request_id);
    return MOS_OK;
}

mos_result_t mos_intents_submit_native(const char* source_id,
                                       const mos_intent_t* intent,
                                       uint32_t intent_size,
                                       uint32_t* request_id_out) {
    if (!mos_intents_ready()) return MOS_ERR_UNSUPPORTED;
    if (!lock_intents()) return MOS_ERR_UNSUPPORTED;
    const mos_result_t rc = submit_locked(source_id, 0, false, intent, intent_size,
                                          request_id_out);
    unlock_intents();
    return rc;
}

mos_result_t mos_intents_submit_app(const char* app_id, uint32_t permissions,
                                    const mos_intent_t* intent, uint32_t intent_size,
                                    uint32_t* request_id_out) {
    if (!mos_intents_ready()) return MOS_ERR_UNSUPPORTED;
    if (app_id == NULL || app_id[0] == '\0') return MOS_ERR_DENIED;
    if (!lock_intents()) return MOS_ERR_UNSUPPORTED;
    const mos_result_t rc = submit_locked(app_id, permissions, true, intent, intent_size,
                                          request_id_out);
    unlock_intents();
    return rc;
}

/* -------------------------------------------------------------- dispatch */

mos_result_t mos_intents_dispatch(mos_intent_dispatch_t* out, uint32_t out_size,
                                  bool ui_busy) {
    if (out == NULL || out_size < (uint32_t)sizeof(mos_intent_dispatch_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_INTENT_DISPATCH_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_intent_dispatch_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    if (!mos_intents_ready()) return MOS_ERR_UNSUPPORTED;
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->version = MOS_INTENT_DISPATCH_VERSION;
    if (!lock_intents()) return MOS_ERR_UNSUPPORTED;
    if (!s_active.active || s_active.phase != PHASE_QUEUED) {
        out->request_id = 0;
        unlock_intents();
        return MOS_OK;
    }
    const uint32_t action = s_active.action;
    const uint32_t request_id = s_active.request_id;
    snprintf(out->source_id, sizeof(out->source_id), "%s", s_active.source_id);
    out->request_id = request_id;
    out->action = action;
    if (ui_busy) {
        finish_locked(MOS_INTENT_OUTCOME_BUSY);
        out->outcome = MOS_INTENT_OUTCOME_BUSY;
        out->dispatch = false;
        unlock_intents();
        return MOS_OK;
    }
    const route_info_t* route = route_for(action);
    if (route == NULL) {
        finish_locked(MOS_INTENT_OUTCOME_UNSUPPORTED);
        out->outcome = MOS_INTENT_OUTCOME_UNSUPPORTED;
        out->dispatch = false;
        unlock_intents();
        return MOS_OK;
    }
    snprintf(out->target_id, sizeof(out->target_id), "%s", route->owner_id);
    out->native_target = route->native;
    if (route->native) {
        s_active.phase = PHASE_ROUTING;
        snprintf(s_active.target_id, sizeof(s_active.target_id), "%s", route->owner_id);
        s_active.native_target = true;
        out->dispatch = true;
        out->outcome = MOS_INTENT_OUTCOME_NONE;
        out->intent = s_active.intent;
        unlock_intents();
        return MOS_OK;
    }
    const mos_app_record_t* record = mos_registry_find(route->owner_id);
    uint32_t failure = MOS_INTENT_OUTCOME_NONE;
    if (record == NULL) {
        failure = MOS_INTENT_OUTCOME_UNAVAILABLE;
        RT_LOGW("operation=intent stage=dispatch action=%u target=%s result=missing",
                (unsigned)action, route->owner_id);
    } else if ((record->intents & mos_intents_action_bit(action)) == 0) {
        failure = MOS_INTENT_OUTCOME_UNAVAILABLE;
        RT_LOGW("operation=intent stage=dispatch action=%u target=%s result=undeclared",
                (unsigned)action, route->owner_id);
    } else if (!mos_intents_handler_permitted(action, record->permissions)) {
        failure = MOS_INTENT_OUTCOME_DENIED;
        RT_LOGE("operation=intent stage=permission target=%s result=denied",
                route->owner_id);
    }
    if (failure != MOS_INTENT_OUTCOME_NONE) {
        finish_locked(failure);
        out->dispatch = false;
        out->outcome = failure;
        unlock_intents();
        return MOS_OK;
    }
    s_active.phase = PHASE_ROUTING;
    snprintf(s_active.target_id, sizeof(s_active.target_id), "%s", route->owner_id);
    s_active.native_target = false;
    out->dispatch = true;
    out->outcome = MOS_INTENT_OUTCOME_NONE;
    out->intent = s_active.intent;
    unlock_intents();
    return MOS_OK;
}

void mos_intents_route_ack(uint32_t request_id, bool launched) {
    if (!mos_intents_ready() || !lock_intents()) return;
    if (!s_active.active || s_active.phase != PHASE_ROUTING ||
        s_active.request_id != request_id) {
        unlock_intents();
        return;
    }
    if (launched) {
        s_active.phase = PHASE_HANDLER;
    } else {
        finish_locked(MOS_INTENT_OUTCOME_FAILED);
    }
    unlock_intents();
}

mos_result_t mos_intents_finish_native(uint32_t request_id, uint32_t outcome) {
    if (!mos_intents_outcome_terminal(outcome)) return MOS_ERR_INVALID;
    if (!mos_intents_ready()) return MOS_ERR_UNSUPPORTED;
    if (!lock_intents()) return MOS_ERR_UNSUPPORTED;
    if (!s_active.active || s_active.request_id != request_id) {
        unlock_intents();
        return MOS_ERR_INVALID;
    }
    finish_locked(outcome);
    unlock_intents();
    return MOS_OK;
}

uint32_t mos_intents_active_request_id(void) {
    if (!mos_intents_ready() || !lock_intents()) return 0;
    const uint32_t id = s_active.active ? s_active.request_id : 0;
    unlock_intents();
    return id;
}

/* ------------------------------------------------------- handler/status */

static bool handler_allowed_locked(const char* app_id, uint32_t permissions) {
    if (!s_active.active || (s_active.phase != PHASE_HANDLER && s_active.phase != PHASE_ROUTING) ||
        s_active.native_target || app_id == NULL || app_id[0] == '\0' ||
        strcmp(app_id, s_active.target_id) != 0) {
        return false;
    }
    const char* owner = NULL;
    bool native = false;
    if (!mos_intents_fixed_owner(s_active.action, &owner, &native) || native ||
        strcmp(owner, app_id) != 0) {
        return false;
    }
    const mos_app_record_t* record = mos_registry_find(app_id);
    if (record == NULL ||
        (record->intents & mos_intents_action_bit(s_active.action)) == 0) {
        return false;
    }
    return mos_intents_handler_permitted(s_active.action, permissions);
}

mos_result_t mos_intents_status_app(const char* app_id, mos_intent_result_t* out,
                                    uint32_t out_size) {
    const mos_result_t out_rc = validate_result_out(out, out_size);
    if (out_rc != MOS_OK) return out_rc;
    if (!mos_intents_ready()) return MOS_ERR_UNSUPPORTED;
    if (!lock_intents()) return MOS_ERR_UNSUPPORTED;
    if (s_active.active) {
        const bool allowed = app_id != NULL &&
            (strcmp(app_id, s_active.source_id) == 0 ||
             (!s_active.native_target && strcmp(app_id, s_active.target_id) == 0));
        if (!allowed) {
            unlock_intents();
            return MOS_ERR_DENIED;
        }
        fill_result(out, s_active.request_id, s_active.action, MOS_INTENT_STATE_PENDING,
                    MOS_INTENT_OUTCOME_NONE);
        unlock_intents();
        return MOS_OK;
    }
    if (s_last.valid) {
        const bool allowed = app_id != NULL &&
            (strcmp(app_id, s_last.source_id) == 0 ||
             (!s_last.native_target && strcmp(app_id, s_last.target_id) == 0));
        if (!allowed) {
            unlock_intents();
            return MOS_ERR_DENIED;
        }
        fill_result(out, s_last.request_id, s_last.action, MOS_INTENT_STATE_DONE,
                    s_last.outcome);
        unlock_intents();
        return MOS_OK;
    }
    fill_result(out, 0, 0, MOS_INTENT_STATE_IDLE, MOS_INTENT_OUTCOME_NONE);
    unlock_intents();
    return MOS_OK;
}

mos_result_t mos_intents_take_app(const char* app_id, uint32_t permissions,
                                  uint32_t request_id, mos_intent_t* out,
                                  uint32_t out_size) {
    const mos_result_t out_rc = validate_intent_out(out, out_size);
    if (out_rc != MOS_OK) return out_rc;
    if (!mos_intents_ready()) return MOS_ERR_UNSUPPORTED;
    if (!lock_intents()) return MOS_ERR_UNSUPPORTED;
    if (!s_active.active || (s_active.phase != PHASE_HANDLER && s_active.phase != PHASE_ROUTING) ||
        s_active.request_id != request_id) {
        unlock_intents();
        return MOS_ERR_INVALID;
    }
    if (!handler_allowed_locked(app_id, permissions)) {
        RT_LOGE("operation=intent stage=take app=%s request=%u result=denied",
                app_id != NULL ? app_id : "", (unsigned)request_id);
        unlock_intents();
        return MOS_ERR_DENIED;
    }
    *out = s_active.intent;
    out->struct_size = (uint32_t)sizeof(mos_intent_t);
    out->version = MOS_INTENT_VERSION;
    unlock_intents();
    return MOS_OK;
}

mos_result_t mos_intents_finish_app(const char* app_id, uint32_t permissions,
                                    uint32_t request_id, uint32_t outcome) {
    if (!mos_intents_outcome_terminal(outcome)) return MOS_ERR_INVALID;
    if (!mos_intents_ready()) return MOS_ERR_UNSUPPORTED;
    if (!lock_intents()) return MOS_ERR_UNSUPPORTED;
    if (!s_active.active || (s_active.phase != PHASE_HANDLER && s_active.phase != PHASE_ROUTING) ||
        s_active.request_id != request_id) {
        unlock_intents();
        return MOS_ERR_INVALID;
    }
    if (!handler_allowed_locked(app_id, permissions)) {
        RT_LOGE("operation=intent stage=finish app=%s request=%u result=denied",
                app_id != NULL ? app_id : "", (unsigned)request_id);
        unlock_intents();
        return MOS_ERR_DENIED;
    }
    finish_locked(outcome);
    unlock_intents();
    return MOS_OK;
}

/* -------------------------------------------------------------- lifecycle */

void mos_intents_on_app_released(const char* app_id) {
    if (app_id == NULL || app_id[0] == '\0') return;
    if (!mos_intents_ready() || !lock_intents()) return;
    if (s_active.active) {
        if (s_active.phase == PHASE_QUEUED &&
            strcmp(app_id, s_active.source_id) == 0) {
            /* Source closed before the UI pump routed it: cancel, no orphan. */
            finish_locked(MOS_INTENT_OUTCOME_CANCELLED);
        } else if ((s_active.phase == PHASE_HANDLER || s_active.phase == PHASE_ROUTING) && !s_active.native_target &&
                   strcmp(app_id, s_active.target_id) == 0) {
            /* Handler closed without finishing: cancel. */
            finish_locked(MOS_INTENT_OUTCOME_CANCELLED);
        }
        /* PHASE_ROUTING: the shell is closing the previous foreground app as
         * part of navigation; the routed request must survive until ack.
         * PHASE_HANDLER source release: source was intentionally closed. */
    }
    unlock_intents();
}
