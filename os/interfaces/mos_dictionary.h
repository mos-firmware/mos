#pragma once
/* Offline local dictionary lookup service (P1-07).
 *
 * Read-only, indexed `.mosdict` v1 lookup for a selected word. The primary
 * source is <sd-root>/metalio/e-ink/shared/dictionary/mosdict.bin when valid;
 * otherwise the licensed built-in seed data compiled into the image answers.
 * Lookup never writes or migrates files and never waits on the network.
 *
 * Concurrent callers are serialized internally. A result is a caller-owned
 * heap snapshot with fixed inline buffers; free it with
 * mos_dictionary_result_free(). No caller pointers or app handles are kept.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_DICTIONARY_SHARED_REL_PATH "metalio/e-ink/shared/dictionary/mosdict.bin"

/* Output/query caps documented in docs/DICTIONARY-DATA-CONTRACT.md. */
#define MOS_DICTIONARY_MAX_WORD_BYTES 63u
#define MOS_DICTIONARY_MAX_POS_BYTES 23u
#define MOS_DICTIONARY_MAX_MEANINGS 4u
#define MOS_DICTIONARY_MAX_DEFINITIONS_PER_MEANING 4u
#define MOS_DICTIONARY_MAX_DEFINITION_BYTES 320u
#define MOS_DICTIONARY_MAX_EXAMPLE_BYTES 200u

/* Explicit states. UNUSED appears only in the shared_status/seed_status
 * diagnostic fields of a result. */
typedef enum {
    MOS_DICTIONARY_UNUSED = -1,
    MOS_DICTIONARY_OK = 0,
    MOS_DICTIONARY_NOT_FOUND = 1,
    MOS_DICTIONARY_UNSUPPORTED = 2,
    MOS_DICTIONARY_MISSING = 3,
    MOS_DICTIONARY_CORRUPT = 4,
    MOS_DICTIONARY_RESOURCE = 5,
    MOS_DICTIONARY_ERROR = 6,
    MOS_DICTIONARY_INVALID_ARGUMENT = 7, /* query/out invalid; no snapshot */
} mos_dictionary_status_t;

typedef enum {
    MOS_DICTIONARY_LAYER_NONE = 0,
    MOS_DICTIONARY_LAYER_SEED = 1,
    MOS_DICTIONARY_LAYER_SHARED = 2,
} mos_dictionary_layer_t;

typedef struct {
    char text[MOS_DICTIONARY_MAX_DEFINITION_BYTES + 1];
    char example[MOS_DICTIONARY_MAX_EXAMPLE_BYTES + 1];
    bool text_truncated;
    bool example_truncated;
} mos_dictionary_definition_t;

typedef struct {
    char part_of_speech[MOS_DICTIONARY_MAX_POS_BYTES + 1];
    uint8_t definition_count;
    mos_dictionary_definition_t definitions[MOS_DICTIONARY_MAX_DEFINITIONS_PER_MEANING];
} mos_dictionary_meaning_t;

typedef struct {
    mos_dictionary_status_t status;
    /* Per-source outcome while a lookup attempted shared and/or seed. */
    mos_dictionary_status_t shared_status;
    mos_dictionary_status_t seed_status;
    mos_dictionary_layer_t layer; /* source that produced OK/NOT_FOUND */
    bool fell_back;               /* answered from seed instead of shared */
    bool truncated;               /* any meaning/definition/text cap hit */
    uint8_t source;               /* format source: 1 WordNet 3.1, 2 Wiktionary */
    char word[MOS_DICTIONARY_MAX_WORD_BYTES + 1]; /* normalized query */
    uint8_t meaning_count;
    mos_dictionary_meaning_t meanings[MOS_DICTIONARY_MAX_MEANINGS];
} mos_dictionary_result_t;

/* Startup-only hook: call before Reader/consumer tasks start. On firmware,
 * lookup fails safely until initialized. Host uses a static pthread mutex. */
void mos_dictionary_init(void);

/* Restore default paths and clear in-memory lookup state. No file is touched. */
void mos_dictionary_reset(void);

/* Host-test/embedder path override. Copies both strings; NULL or "" restores
 * the default for that item. Host builds have no embedded seed or HAL root.
 * Returns 0 on success, -1 when a path is too long or the lock is unavailable. */
int mos_dictionary_set_paths(const char* sd_root, const char* seed_path);

/* Normalize and look up an ASCII word: case-folded, leading/trailing ASCII
 * whitespace/punctuation trimmed, interior apostrophe/hyphen kept. On
 * INVALID_ARGUMENT, or RESOURCE when the snapshot itself cannot be allocated,
 * *out is NULL. Otherwise *out is a result snapshot the caller owns and must
 * free with mos_dictionary_result_free(); this includes NOT_FOUND and all
 * dictionary-data failure states. */
mos_dictionary_status_t mos_dictionary_lookup(const char* query,
                                              mos_dictionary_result_t** out);

/* Free a result returned by mos_dictionary_lookup(). NULL is a safe no-op. */
void mos_dictionary_result_free(mos_dictionary_result_t* result);

#ifdef __cplusplus
}
#endif
