/* Private settings store for the services component (W28).
 *
 * The public contract is mos_services.h; this header exists so the key
 * validation, NVS-key mapping and integer conversion can be unit tested on
 * the host without ESP-IDF (see host_test/run.sh).
 *
 * NVS keys are limited to 15 bytes (NVS_KEY_NAME_MAX_SIZE - 1) while the
 * shell already uses longer logical keys such as "display.home_variant".
 * Short, charset-safe keys are stored verbatim; everything else is mapped to
 * "h" + 14 hex digits (FNV-1a 64). The logical name never reaches NVS.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Logical key limits (strlen, bytes). */
#define MOS_SETTINGS_KEY_MAX 63
/* Physical NVS key, including the NUL. */
#define MOS_SETTINGS_NVS_KEY_MAX 16
/* Largest value we accept before NVS itself would refuse it. */
#define MOS_SETTINGS_VALUE_MAX 3900u

/* One string namespace. get() writes a NUL-terminated value and returns false
 * for a missing key or when max_bytes is too small. set() persists and
 * commits. Both must be safe to call from several tasks. */
typedef struct {
    bool (*get)(void* ctx, const char* nvs_key, char* out, uint32_t max_bytes);
    bool (*set)(void* ctx, const char* nvs_key, const char* value);
} mos_settings_backend_t;

typedef struct {
    const mos_settings_backend_t* backend;
    void* ctx;
} mos_settings_store_t;

/* A logical key is 1..63 printable, non-space ASCII bytes. */
bool mos_settings_key_valid(const char* key);

/* Maps a logical key to its physical NVS key. Returns false for an invalid
 * key. out must hold MOS_SETTINGS_NVS_KEY_MAX bytes. */
bool mos_settings_nvs_key(const char* key, char out[MOS_SETTINGS_NVS_KEY_MAX]);

void mos_settings_store_init(mos_settings_store_t* store, const mos_settings_backend_t* backend,
                             void* ctx);

/* Missing keys return false and leave out as "". Too-small buffers return
 * false without a partial copy. */
bool mos_settings_store_get(mos_settings_store_t* store, const char* key, char* out,
                            uint32_t max_bytes);
bool mos_settings_store_set(mos_settings_store_t* store, const char* key, const char* value);

/* Integers are stored as decimal strings so app ABI setting_get() can read
 * them. get_int() returns fallback for a missing key or malformed value. */
int32_t mos_settings_store_get_int(mos_settings_store_t* store, const char* key, int32_t fallback);
bool mos_settings_store_set_int(mos_settings_store_t* store, const char* key, int32_t value);

/* Strict decimal: optional '-', one or more digits, nothing else. No "+",
 * no whitespace, no leading/trailing garbage. Supports INT32_MIN. */
bool mos_settings_parse_int(const char* text, int32_t* out);
bool mos_settings_format_int(int32_t value, char* out, uint32_t max_bytes);

#ifdef __cplusplus
}
#endif
