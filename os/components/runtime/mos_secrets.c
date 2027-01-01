/* Secrets in NVS. Namespace and key names are SHA-256 prefixes so values are
 * not discoverable from the filesystem and never touch SD. */
#include <stdio.h>
#include <string.h>

#include "nvs.h"
#include "nvs_flash.h"

#include "mos_hash.h"
#include "mos_rt.h"
#include "mos_secrets.h"

static bool s_nvs_attempted;
static bool s_nvs_ok;

bool mos_secrets_available(void) {
    if (s_nvs_attempted) {
        return s_nvs_ok;
    }
    s_nvs_attempted = true;
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* Never erase automatically: a full or incompatible partition is a
         * system problem, and erasing would destroy other components' data. */
        RT_LOGE("operation=secrets stage=nvs_init result=%s", esp_err_to_name(err));
        s_nvs_ok = false;
        return false;
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        RT_LOGE("operation=secrets stage=nvs_init result=%s", esp_err_to_name(err));
        s_nvs_ok = false;
        return false;
    }
    s_nvs_ok = true;
    return true;
}

static bool hash_name(const char* first, const char* second, char* out, size_t cap) {
    if (out == NULL || cap < 16) {
        return false;
    }
    mos_sha256_t* sha = mos_sha256_new();
    if (sha == NULL) {
        return false;
    }
    mos_sha256_update(sha, first, strlen(first));
    if (second != NULL) {
        mos_sha256_update(sha, "\0", 1);
        mos_sha256_update(sha, second, strlen(second));
    }
    uint8_t digest[32];
    mos_sha256_final(sha, digest);
    mos_sha256_free(sha);
    char hex[65];
    mos_sha256_hex(digest, hex);
    /* 15 NVS chars: namespace "s" + 14, key 15. Truncation is the point;
     * an explicit copy keeps -Os format-truncation warnings quiet. */
    size_t n = cap - 1 < 63 ? cap - 1 : 63;
    memcpy(out, hex + 1, n);
    out[n] = '\0';
    return true;
}

static bool namespace_for(const char* app_id, char* out, size_t cap) {
    char hex[16];
    if (app_id == NULL || app_id[0] == '\0' || cap < 16) {
        return false;
    }
    if (!hash_name(app_id, NULL, hex, sizeof(hex))) {
        return false;
    }
    snprintf(out, cap, "s%.14s", hex);
    return true;
}

static bool key_for(const char* key, char* out, size_t cap) {
    char hex[16];
    if (key == NULL || key[0] == '\0' || cap < 16) {
        return false;
    }
    if (!hash_name(key, NULL, hex, sizeof(hex))) {
        return false;
    }
    snprintf(out, cap, "%.15s", hex);
    return true;
}

static bool key_valid(const char* key) {
    if (key == NULL) {
        return false;
    }
    size_t len = strlen(key);
    if (len == 0 || len > MOS_SECRET_KEY_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)key[i];
        if (c < 0x20 || c == 0x7F) {
            return false;
        }
    }
    return true;
}

bool mos_secrets_set(const char* app_id, const char* key, const char* value) {
    if (!mos_secrets_available() || !key_valid(key) || value == NULL) {
        return false;
    }
    size_t len = strlen(value);
    if (len > MOS_SECRET_VALUE_MAX) {
        RT_LOGE("operation=secret_set result=too_large");
        return false;
    }
    /* NVS blobs cannot be zero length; store a single NUL sentinel instead. */
    const char empty = '\0';
    const void* payload = len > 0 ? (const void*)value : (const void*)&empty;
    size_t payload_len = len > 0 ? len : 1;
    char ns[16];
    char nvs_key[16];
    if (!namespace_for(app_id, ns, sizeof(ns)) || !key_for(key, nvs_key, sizeof(nvs_key))) {
        return false;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        RT_LOGE("operation=secret_set stage=nvs_open result=%s", esp_err_to_name(err));
        return false;
    }
    err = nvs_set_blob(handle, nvs_key, payload, payload_len);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        RT_LOGE("operation=secret_set stage=nvs_write result=%s", esp_err_to_name(err));
        return false;
    }
    return true;
}

bool mos_secrets_get(const char* app_id, const char* key, char* out, uint32_t max_bytes) {
    if (!mos_secrets_available() || !key_valid(key) || out == NULL || max_bytes == 0) {
        return false;
    }
    char ns[16];
    char nvs_key[16];
    if (!namespace_for(app_id, ns, sizeof(ns)) || !key_for(key, nvs_key, sizeof(nvs_key))) {
        return false;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(ns, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return false;
    }
    if (err != ESP_OK) {
        RT_LOGE("operation=secret_get stage=nvs_open result=%s", esp_err_to_name(err));
        return false;
    }
    size_t len = 0;
    err = nvs_get_blob(handle, nvs_key, NULL, &len);
    if (err != ESP_OK) {
        nvs_close(handle);
        return false;
    }
    if (len + 1 > max_bytes) {
        nvs_close(handle);
        RT_LOGE("operation=secret_get result=too_large");
        return false;
    }
    err = nvs_get_blob(handle, nvs_key, out, &len);
    nvs_close(handle);
    if (err != ESP_OK) {
        return false;
    }
    if (len == 1 && out[0] == '\0') {
        out[0] = '\0';
        return true;
    }
    out[len] = '\0';
    return true;
}

bool mos_secrets_remove(const char* app_id, const char* key) {
    if (!mos_secrets_available() || !key_valid(key)) {
        return false;
    }
    char ns[16];
    char nvs_key[16];
    if (!namespace_for(app_id, ns, sizeof(ns)) || !key_for(key, nvs_key, sizeof(nvs_key))) {
        return false;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return false;
    }
    err = nvs_erase_key(handle, nvs_key);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err == ESP_OK;
}

bool mos_secrets_erase_app(const char* app_id) {
    if (!mos_secrets_available()) {
        return false;
    }
    char ns[16];
    if (!namespace_for(app_id, ns, sizeof(ns))) {
        return false;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err == ESP_ERR_NVS_NOT_FOUND; /* nothing stored */
    }
    err = nvs_erase_all(handle);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err == ESP_OK;
}
