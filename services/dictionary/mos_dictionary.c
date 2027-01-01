/* Offline dictionary lookup service (P1-07).
 *
 * Owns a small static workspace, serializes callers with a lock, prefers the
 * shared full dictionary on SD when valid, and falls back to the licensed
 * built-in seed artifact. Lookups only open files read-only and never retain
 * an open file handle or caller pointer between calls. */
#include "mos_dictionary.h"

#include <stdlib.h>
#include <string.h>

#include "dictionary_format.h"

#if defined(MOS_DICTIONARY_HOST)
#include <pthread.h>
#else
#include "mos_hal.h"
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#endif
#include "mos_placement.h"

#define DICT_PATH_MAX 512u
#define DICT_SHARED_PATH_MAX 1024u
#define DICT_QUERY_SCAN_MAX 256u

_Static_assert(sizeof(mos_dictionary_result_t) <= 16384u,
               "dictionary result snapshot grew past its bounded budget");

#if defined(MOS_DICTIONARY_EMBEDDED_SEED) && !defined(MOS_DICTIONARY_HOST)
extern const uint8_t dictionary_seed_start[] asm("_binary_seed_mosdict_start");
extern const uint8_t dictionary_seed_end[] asm("_binary_seed_mosdict_end");
#endif

typedef struct {
    char sd_root[DICT_PATH_MAX];
    char seed_path[DICT_PATH_MAX];
    dict_workspace_t workspace;
} dictionary_state_t;

static MOS_PSRAM_BSS dictionary_state_t s_state;

/* ---------------------------------------------------------------- locking -- */

#if defined(MOS_DICTIONARY_HOST)

static pthread_mutex_t s_mutex = PTHREAD_MUTEX_INITIALIZER;

static bool service_lock(void) {
    return pthread_mutex_lock(&s_mutex) == 0;
}

static void service_unlock(void) {
    (void)pthread_mutex_unlock(&s_mutex);
}

#else

static StaticSemaphore_t s_mutex_storage;
static SemaphoreHandle_t s_mutex;
/* Initialized once by app_main before Reader/consumer tasks can run. */
static bool service_lock(void) {
    if (s_mutex == NULL) return false;
    return xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE;
}

static void service_unlock(void) {
    if (s_mutex != NULL) {
        xSemaphoreGive(s_mutex);
    }
}

#endif

/* -------------------------------------------------------------- paths ----- */

static size_t bounded_len(const char* text, size_t cap) {
    size_t n = 0;
    while (n < cap && text[n] != '\0') {
        ++n;
    }
    return n;
}

static bool copy_override(char* dst, size_t cap, const char* src) {
    if (src == NULL || src[0] == '\0') {
        dst[0] = '\0';
        return true;
    }
    const size_t len = bounded_len(src, cap);
    if (len >= cap) {
        return false;
    }
    memcpy(dst, src, len + 1u);
    return true;
}

void mos_dictionary_init(void) {
#if !defined(MOS_DICTIONARY_HOST)
    /* Startup-only: no allocation and no spin waiting on another UI task. */
    if (s_mutex == NULL) s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_storage);
#endif
}

void mos_dictionary_reset(void) {
    if (!service_lock()) {
        return;
    }
    memset(&s_state, 0, sizeof s_state);
    service_unlock();
}

int mos_dictionary_set_paths(const char* sd_root, const char* seed_path) {
    if (!service_lock()) {
        return -1;
    }
    char root_tmp[DICT_PATH_MAX] = {0};
    char seed_tmp[DICT_PATH_MAX] = {0};
    root_tmp[0] = '\0';
    seed_tmp[0] = '\0';
    const bool ok = copy_override(root_tmp, sizeof root_tmp, sd_root) &&
                    copy_override(seed_tmp, sizeof seed_tmp, seed_path);
    if (ok) {
        memcpy(s_state.sd_root, root_tmp, sizeof root_tmp);
        memcpy(s_state.seed_path, seed_tmp, sizeof seed_tmp);
    }
    service_unlock();
    return ok ? 0 : -1;
}

static bool sd_ready(void) {
#if defined(MOS_DICTIONARY_HOST)
    return true;
#else
    return mos_hal_sd_ready();
#endif
}

static bool build_shared_path(char* out, size_t cap) {
    const char* root;
#if defined(MOS_DICTIONARY_HOST)
    if (s_state.sd_root[0] == '\0') {
        return false;
    }
    root = s_state.sd_root;
#else
    root = s_state.sd_root[0] != '\0' ? s_state.sd_root : mos_hal_sd_root();
    if (root == NULL || root[0] == '\0') {
        return false;
    }
#endif
    const size_t rlen = bounded_len(root, cap);
    if (rlen == 0 || rlen >= cap) {
        return false;
    }
    const char* const rel = MOS_DICTIONARY_SHARED_REL_PATH;
    const size_t rel_len = sizeof(MOS_DICTIONARY_SHARED_REL_PATH) - 1u;
    const size_t sep = (root[rlen - 1u] == '/') ? 0u : 1u;
    const size_t total = rlen + sep + rel_len + 1u;
    if (total > cap) {
        return false;
    }
    memcpy(out, root, rlen);
    size_t at = rlen;
    if (sep != 0) {
        out[at++] = '/';
    }
    memcpy(out + at, rel, rel_len + 1u);
    return true;
}

static mos_dictionary_status_t open_seed_backend(dict_backend_t* backend) {
    if (s_state.seed_path[0] != '\0') {
        return dict_backend_open_file(backend, s_state.seed_path);
    }
#if defined(MOS_DICTIONARY_EMBEDDED_SEED) && !defined(MOS_DICTIONARY_HOST)
    const uintptr_t start = (uintptr_t)dictionary_seed_start;
    const uintptr_t end = (uintptr_t)dictionary_seed_end;
    if (start == 0 || end <= start) {
        return MOS_DICTIONARY_MISSING;
    }
    const size_t len = (size_t)(end - start);
    return dict_backend_open_memory(backend, dictionary_seed_start, len);
#else
    (void)backend;
    return MOS_DICTIONARY_MISSING;
#endif
}

/* ------------------------------------------------------------ query text -- */

static bool ascii_alnum(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

/* Trim ASCII whitespace/punctuation from the ends; lowercase ASCII; keep
 * interior apostrophe/hyphen. Non-ASCII or other interior symbols are
 * reported UNSUPPORTED. A normalized word longer than the v1 headword limit
 * is reported through *overlong (the caller returns NOT_FOUND). */
static mos_dictionary_status_t normalize_query(const char* query,
                                               char out[MOS_DICTIONARY_MAX_WORD_BYTES + 1],
                                               size_t* out_len, bool* overlong) {
    *out_len = 0;
    *overlong = false;
    out[0] = '\0';
    size_t len = 0;
    while (len <= DICT_QUERY_SCAN_MAX && query[len] != '\0') {
        ++len;
    }
    if (len > DICT_QUERY_SCAN_MAX || len == 0) {
        return MOS_DICTIONARY_INVALID_ARGUMENT;
    }
    bool saw_high = false;
    for (size_t i = 0; i < len; ++i) {
        if ((unsigned char)query[i] >= 0x80u) {
            saw_high = true;
        }
    }
    size_t start = 0;
    size_t end = len;
    while (start < end) {
        const unsigned char c = (unsigned char)query[start];
        if (c < 0x80u && !ascii_alnum(c)) {
            ++start;
        } else {
            break;
        }
    }
    while (end > start) {
        const unsigned char c = (unsigned char)query[end - 1u];
        if (c < 0x80u && !ascii_alnum(c)) {
            --end;
        } else {
            break;
        }
    }
    if (start == end) {
        return saw_high ? MOS_DICTIONARY_UNSUPPORTED : MOS_DICTIONARY_INVALID_ARGUMENT;
    }
    size_t n = 0;
    for (size_t i = start; i < end; ++i) {
        unsigned char c = (unsigned char)query[i];
        if (c >= 0x80u) {
            return MOS_DICTIONARY_UNSUPPORTED;
        }
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '\'' || c == '-')) {
            return MOS_DICTIONARY_UNSUPPORTED;
        }
        if (n < MOS_DICTIONARY_MAX_WORD_BYTES) {
            out[n++] = (char)c;
        } else {
            *overlong = true;
        }
    }
    out[n] = '\0';
    *out_len = n;
    return MOS_DICTIONARY_OK;
}

static int failure_rank(mos_dictionary_status_t status) {
    switch (status) {
        case MOS_DICTIONARY_RESOURCE:
            return 5;
        case MOS_DICTIONARY_ERROR:
            return 4;
        case MOS_DICTIONARY_CORRUPT:
            return 3;
        case MOS_DICTIONARY_UNSUPPORTED:
            return 2;
        case MOS_DICTIONARY_MISSING:
            return 1;
        default:
            return 0;
    }
}

static mos_dictionary_status_t combine_failure(mos_dictionary_status_t shared,
                                               mos_dictionary_status_t seed) {
    if (failure_rank(seed) > failure_rank(shared)) {
        return seed;
    }
    if (failure_rank(shared) > 0) {
        return shared;
    }
    if (failure_rank(seed) > 0) {
        return seed;
    }
    return MOS_DICTIONARY_ERROR;
}

/* ------------------------------------------------------------ base forms -- */

/* Dictionaries list base forms ("revolutionary", "run"), while books use
 * every form ("revolutionaries", "running"). When the word itself is missing,
 * try the base forms WordNet's own morphology would (plural, past, -ing,
 * comparative), plus a doubled final consonant (stopped -> stop), possessives
 * and -ly adverbs. Irregular forms (went, mice) need the dictionary file to
 * list them as headwords; build_mosdict.py adds WordNet's exception lists. */
#define DICT_MAX_FORMS 16

typedef struct {
    const char* suffix;
    const char* replace;
} dict_rule_t;

static const dict_rule_t k_rules[] = {
    {"'s", ""},    {"s'", "s"},    {"ies", "y"},  {"ses", "s"},  {"xes", "x"},
    {"zes", "z"},  {"ches", "ch"}, {"shes", "sh"}, {"men", "man"}, {"es", "e"},
    {"es", ""},    {"s", ""},      {"ied", "y"},  {"ed", "e"},   {"ed", ""},
    {"ing", "e"},  {"ing", ""},    {"ier", "y"},  {"iest", "y"}, {"er", "e"},
    {"er", ""},    {"est", "e"},   {"est", ""},   {"ily", "y"},  {"ly", ""},
};

static bool is_vowel(char c) {
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u';
}

static size_t add_form(char forms[][MOS_DICTIONARY_MAX_WORD_BYTES + 1], size_t count,
                       const char* word, size_t len) {
    if (count >= DICT_MAX_FORMS || len < 2 || len > MOS_DICTIONARY_MAX_WORD_BYTES) return count;
    for (size_t i = 0; i < count; ++i) {
        if (strlen(forms[i]) == len && memcmp(forms[i], word, len) == 0) return count;
    }
    memcpy(forms[count], word, len);
    forms[count][len] = '\0';
    return count + 1;
}

static size_t base_forms(const char* word, size_t len,
                         char forms[][MOS_DICTIONARY_MAX_WORD_BYTES + 1]) {
    size_t count = 0;
    for (size_t r = 0; r < sizeof k_rules / sizeof k_rules[0]; ++r) {
        const size_t sl = strlen(k_rules[r].suffix);
        const size_t rl = strlen(k_rules[r].replace);
        if (len <= sl + 1 || memcmp(word + len - sl, k_rules[r].suffix, sl) != 0) continue;
        const size_t stem = len - sl;
        char buf[MOS_DICTIONARY_MAX_WORD_BYTES + 1];
        if (stem + rl > MOS_DICTIONARY_MAX_WORD_BYTES) continue;
        memcpy(buf, word, stem);
        memcpy(buf + stem, k_rules[r].replace, rl);
        count = add_form(forms, count, buf, stem + rl);
        /* stopped -> stop, running -> run, bigger -> big */
        if (rl == 0 && stem >= 3 && buf[stem - 1] == buf[stem - 2] && !is_vowel(buf[stem - 1]) &&
            (!strcmp(k_rules[r].suffix, "ed") || !strcmp(k_rules[r].suffix, "ing") ||
             !strcmp(k_rules[r].suffix, "er") || !strcmp(k_rules[r].suffix, "est"))) {
            count = add_form(forms, count, buf, stem - 1);
        }
    }
    return count;
}

/* The word itself, then its base forms, in one source. On a base-form hit
 * the result names the base form, so the popup shows the word it defines. */
static mos_dictionary_status_t lookup_with_forms(dict_backend_t* backend, const char* word,
                                                 size_t word_len, mos_dictionary_result_t* result) {
    mos_dictionary_status_t st = dict_lookup(backend, &s_state.workspace, word, word_len, result);
    if (st != MOS_DICTIONARY_NOT_FOUND) return st;
    char forms[DICT_MAX_FORMS][MOS_DICTIONARY_MAX_WORD_BYTES + 1];
    const size_t count = base_forms(word, word_len, forms);
    for (size_t i = 0; i < count; ++i) {
        dict_result_clear_payload(result);
        const size_t len = strlen(forms[i]);
        st = dict_lookup(backend, &s_state.workspace, forms[i], len, result);
        if (st == MOS_DICTIONARY_OK) {
            memcpy(result->word, forms[i], len + 1u);
            return st;
        }
        if (st != MOS_DICTIONARY_NOT_FOUND) return st;
    }
    dict_result_clear_payload(result);
    return MOS_DICTIONARY_NOT_FOUND;
}

/* -------------------------------------------------------------- lookup ---- */

mos_dictionary_status_t mos_dictionary_lookup(const char* query,
                                              mos_dictionary_result_t** out) {
    if (out == NULL) {
        return MOS_DICTIONARY_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (query == NULL) {
        return MOS_DICTIONARY_INVALID_ARGUMENT;
    }

    char word[MOS_DICTIONARY_MAX_WORD_BYTES + 1];
    size_t word_len = 0;
    bool overlong = false;
    const mos_dictionary_status_t nst = normalize_query(query, word, &word_len, &overlong);
    if (nst == MOS_DICTIONARY_INVALID_ARGUMENT) {
        return MOS_DICTIONARY_INVALID_ARGUMENT;
    }

    mos_dictionary_result_t* result =
        (mos_dictionary_result_t*)calloc(1, sizeof(mos_dictionary_result_t));
    if (result == NULL) {
        return MOS_DICTIONARY_RESOURCE;
    }
    result->status = MOS_DICTIONARY_ERROR;
    result->shared_status = MOS_DICTIONARY_UNUSED;
    result->seed_status = MOS_DICTIONARY_UNUSED;
    result->layer = MOS_DICTIONARY_LAYER_NONE;

    if (nst == MOS_DICTIONARY_UNSUPPORTED) {
        result->status = MOS_DICTIONARY_UNSUPPORTED;
        *out = result;
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    memcpy(result->word, word, word_len + 1u);
    if (overlong) {
        result->status = MOS_DICTIONARY_NOT_FOUND;
        *out = result;
        return MOS_DICTIONARY_NOT_FOUND;
    }
    if (!service_lock()) {
        result->status = MOS_DICTIONARY_ERROR;
        *out = result;
        return MOS_DICTIONARY_ERROR;
    }

    /* 1. Shared full dictionary, when the card is mounted and the file is valid. */
    mos_dictionary_status_t shared_status = MOS_DICTIONARY_MISSING;
    if (sd_ready()) {
        char path[DICT_SHARED_PATH_MAX];
        if (build_shared_path(path, sizeof path)) {
            dict_backend_t backend;
            shared_status = dict_backend_open_file(&backend, path);
            if (shared_status == MOS_DICTIONARY_OK) {
                const mos_dictionary_status_t st =
                    lookup_with_forms(&backend, word, word_len, result);
                dict_backend_close(&backend);
                if (st == MOS_DICTIONARY_OK || st == MOS_DICTIONARY_NOT_FOUND) {
                    result->status = st;
                    result->shared_status = st;
                    result->seed_status = MOS_DICTIONARY_UNUSED;
                    result->layer = MOS_DICTIONARY_LAYER_SHARED;
                    result->fell_back = false;
                    service_unlock();
                    *out = result;
                    return st;
                }
                shared_status = st;
            }
        }
    }
    result->shared_status = shared_status;

    /* 2. Licensed built-in seed fallback (or host-configured seed path). */
    dict_result_clear_payload(result);
    memcpy(result->word, word, word_len + 1u);
    dict_backend_t seed_backend;
    mos_dictionary_status_t seed_status = open_seed_backend(&seed_backend);
    if (seed_status == MOS_DICTIONARY_OK) {
        const mos_dictionary_status_t st =
            lookup_with_forms(&seed_backend, word, word_len, result);
        dict_backend_close(&seed_backend);
        if (st == MOS_DICTIONARY_OK || st == MOS_DICTIONARY_NOT_FOUND) {
            result->status = st;
            result->shared_status = shared_status;
            result->seed_status = st;
            result->layer = MOS_DICTIONARY_LAYER_SEED;
            result->fell_back = true;
            service_unlock();
            *out = result;
            return st;
        }
        seed_status = st;
    }
    result->seed_status = seed_status;
    dict_result_clear_payload(result);
    result->status = combine_failure(shared_status, seed_status);
    result->layer = MOS_DICTIONARY_LAYER_NONE;
    result->fell_back = false;
    service_unlock();
    *out = result;
    return result->status;
}

void mos_dictionary_result_free(mos_dictionary_result_t* result) {
    free(result);
}
