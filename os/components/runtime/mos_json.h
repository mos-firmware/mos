#pragma once
/* Tiny JSON reader for manifests and directory listings.
 * Bounded, allocation-free, single-document: enough for manifest.json.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_JSON_MAX_NODES 128
#define MOS_JSON_MAX_DEPTH 12
#define MOS_JSON_STR_SCRATCH 4096

typedef enum {
    MOS_JSON_NULL = 0,
    MOS_JSON_BOOL,
    MOS_JSON_NUMBER,
    MOS_JSON_STRING,
    MOS_JSON_ARRAY,
    MOS_JSON_OBJECT,
} mos_json_type_t;

typedef struct {
    mos_json_type_t type;
    const char* str;      /* unescaped string, valid until the doc is reused */
    uint32_t len;         /* string byte length */
    bool boolean;
    bool is_int;
    int64_t integer;
    int32_t first_child;  /* linked children for arrays/objects */
    int32_t next_sibling;
    const char* key;      /* member name for object children */
    uint32_t key_len;
} mos_json_node_t;

typedef struct {
    mos_json_node_t nodes[MOS_JSON_MAX_NODES];
    int32_t count;
    char error[96];
    char scratch[MOS_JSON_STR_SCRATCH];
    uint32_t scratch_used;
} mos_json_doc_t;

/* Parse text[0..len). Returns the root node index, or -1 (doc->error set). */
int32_t mos_json_parse(mos_json_doc_t* doc, const char* text, size_t len);

int32_t mos_json_member(const mos_json_doc_t* doc, int32_t object, const char* key);
const char* mos_json_string(const mos_json_doc_t* doc, int32_t node, uint32_t* len);
bool mos_json_int(const mos_json_doc_t* doc, int32_t node, int64_t* out);
int32_t mos_json_array_first(const mos_json_doc_t* doc, int32_t array);
int32_t mos_json_next(const mos_json_doc_t* doc, int32_t node);

#ifdef __cplusplus
}
#endif
