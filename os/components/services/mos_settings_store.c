/* Settings store: logical key -> NVS key mapping and value conversion.
 *
 * No ESP-IDF dependencies: host_test/run.sh links this file against a fake
 * backend that writes a persistence file. */
#include <stdio.h>
#include <string.h>

#include "mos_settings.h"

/* 14 hex digits + "h" + NUL = 16. */
#define HASH_DIGITS 14
#define HASH_MASK 0x00FFFFFFFFFFFFFFULL

static bool nvs_charset_ok(const char* key) {
    for (const char* p = key; *p; ++p) {
        const char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
            c == '_' || c == '-') {
            continue;
        }
        return false;
    }
    return true;
}

static uint64_t fnv1a64(const char* text) {
    uint64_t hash = 1469598103934665603ULL; /* FNV offset basis */
    for (const unsigned char* p = (const unsigned char*)text; *p; ++p) {
        hash ^= *p;
        hash *= 1099511628211ULL; /* FNV prime */
    }
    return hash;
}

bool mos_settings_key_valid(const char* key) {
    if (key == NULL) {
        return false;
    }
    const size_t len = strnlen(key, MOS_SETTINGS_KEY_MAX + 1);
    if (len == 0 || len > MOS_SETTINGS_KEY_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)key[i];
        /* Printable ASCII, no spaces: keys are developer-facing identifiers,
         * not user text. */
        if (c < 0x21 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

bool mos_settings_nvs_key(const char* key, char out[MOS_SETTINGS_NVS_KEY_MAX]) {
    if (out == NULL || !mos_settings_key_valid(key)) {
        return false;
    }
    const size_t len = strlen(key);
    if (len <= MOS_SETTINGS_NVS_KEY_MAX - 1 && nvs_charset_ok(key)) {
        memcpy(out, key, len + 1);
        return true;
    }
    const uint64_t hash = fnv1a64(key) & HASH_MASK;
    snprintf(out, MOS_SETTINGS_NVS_KEY_MAX, "h%0*llx", HASH_DIGITS,
             (unsigned long long)hash);
    return true;
}

void mos_settings_store_init(mos_settings_store_t* store, const mos_settings_backend_t* backend,
                             void* ctx) {
    if (store == NULL) {
        return;
    }
    store->backend = backend;
    store->ctx = ctx;
}

bool mos_settings_store_get(mos_settings_store_t* store, const char* key, char* out,
                            uint32_t max_bytes) {
    if (store == NULL || store->backend == NULL || store->backend->get == NULL) {
        return false;
    }
    if (out == NULL || max_bytes == 0) {
        return false;
    }
    out[0] = '\0';

    char nvs_key[MOS_SETTINGS_NVS_KEY_MAX];
    if (!mos_settings_nvs_key(key, nvs_key)) {
        return false;
    }
    return store->backend->get(store->ctx, nvs_key, out, max_bytes);
}

bool mos_settings_store_set(mos_settings_store_t* store, const char* key, const char* value) {
    if (store == NULL || store->backend == NULL || store->backend->set == NULL) {
        return false;
    }
    if (value == NULL || strnlen(value, MOS_SETTINGS_VALUE_MAX + 1) > MOS_SETTINGS_VALUE_MAX) {
        return false;
    }
    char nvs_key[MOS_SETTINGS_NVS_KEY_MAX];
    if (!mos_settings_nvs_key(key, nvs_key)) {
        return false;
    }
    return store->backend->set(store->ctx, nvs_key, value);
}

bool mos_settings_parse_int(const char* text, int32_t* out) {
    if (text == NULL || out == NULL || *text == '\0') {
        return false;
    }
    const char* p = text;
    bool negative = false;
    if (*p == '-') {
        negative = true;
        ++p;
    }
    if (*p == '\0') {
        return false;
    }

    int64_t value = 0;
    for (; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        value = value * 10 + (*p - '0');
        /* 2147483648 is accepted so INT32_MIN can round-trip. */
        if (value > 2147483648LL) {
            return false;
        }
    }
    if (negative) {
        value = -value;
    } else if (value > INT32_MAX) {
        return false;
    }
    *out = (int32_t)value;
    return true;
}

bool mos_settings_format_int(int32_t value, char* out, uint32_t max_bytes) {
    if (out == NULL || max_bytes == 0) {
        return false;
    }
    const int written = snprintf(out, max_bytes, "%ld", (long)value);
    return written > 0 && (uint32_t)written < max_bytes;
}

int32_t mos_settings_store_get_int(mos_settings_store_t* store, const char* key,
                                   int32_t fallback) {
    char buffer[16];
    if (!mos_settings_store_get(store, key, buffer, sizeof(buffer))) {
        return fallback;
    }
    int32_t value = 0;
    if (!mos_settings_parse_int(buffer, &value)) {
        return fallback;
    }
    return value;
}

bool mos_settings_store_set_int(mos_settings_store_t* store, const char* key, int32_t value) {
    char buffer[16];
    if (!mos_settings_format_int(value, buffer, sizeof(buffer))) {
        return false;
    }
    return mos_settings_store_set(store, key, buffer);
}
