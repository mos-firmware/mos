#pragma once
/* App-scoped secret store: NVS only, never SD, never enumerable.
 * Keys and values are opaque to the host; the NVS namespace is derived from the
 * app id so a wipe can erase everything without listing keys.
 */
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_SECRET_KEY_MAX 64
#define MOS_SECRET_VALUE_MAX 2048

#ifdef MOS_RT_HOST
/* Host tests build the package code without NVS. */
static inline bool mos_secrets_erase_app(const char* app_id) {
    (void)app_id;
    return true;
}
#else
/* Removes every secret of an app (used when uninstalling without data). */
bool mos_secrets_erase_app(const char* app_id);
#endif

/* True when NVS is available (called lazily; does not erase on error). */
bool mos_secrets_available(void);

/* 0-length values are allowed; oversized values are rejected. */
bool mos_secrets_set(const char* app_id, const char* key, const char* value);
/* Copies the value (NUL terminated). Fails rather than truncating. */
bool mos_secrets_get(const char* app_id, const char* key, char* out, uint32_t max_bytes);
bool mos_secrets_remove(const char* app_id, const char* key);

#ifdef __cplusplus
}
#endif
