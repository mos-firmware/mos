/* manifest.json validation; mirrors tools/mospkg/mospkg.py so the device rejects
 * exactly what the packer rejects (plus the checks the installer needs). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mos_json.h"
#include "mos_intents.h"
#include "mos_manifest.h"
#include "mos_rt.h"

static void fail(char* err, size_t errlen, const char* message) {
    if (err != NULL && errlen > 0) {
        snprintf(err, errlen, "%s", message);
    }
}

bool mos_app_id_valid(const char* id) {
    if (id == NULL) {
        return false;
    }
    size_t len = strlen(id);
    if (len < 3 || len > 47) {
        return false;
    }
    if (!(id[0] >= 'a' && id[0] <= 'z')) {
        return false;
    }
    for (size_t i = 1; i < len; ++i) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
              c == '-')) {
            return false;
        }
    }
    return true;
}

static bool semver_valid(const char* text) {
    if (text == NULL) {
        return false;
    }
    const char* p = text;
    for (int part = 0; part < 3; ++part) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        if (p[0] == '0' && p[1] >= '0' && p[1] <= '9') {
            return false; /* leading zero */
        }
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            ++p;
            if (++digits > 6) {
                return false;
            }
        }
        if (part < 2) {
            if (*p != '.') {
                return false;
            }
            ++p;
        }
    }
    return *p == '\0';
}

static bool hex_digest_valid(const char* text) {
    if (text == NULL || strlen(text) != 64) {
        return false;
    }
    for (int i = 0; i < 64; ++i) {
        char c = text[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

static bool permission_bit(const char* name, uint32_t* out) {
    static const struct {
        const char* name;
        uint32_t bit;
    } kPermissions[] = {
        {"net", MOS_PERM_NET},
        {"shared-storage", MOS_PERM_SHARED_STORAGE},
        {"audio", MOS_PERM_AUDIO},
        {"power", MOS_PERM_POWER},
        {"notify", MOS_PERM_NOTIFY},
        {"vibrate", MOS_PERM_VIBRATE},
        {"tasks", MOS_PERM_TASKS},
        {"secrets", MOS_PERM_SECRETS},
        {"user-read", MOS_PERM_USER_READ},
        {"user-write", MOS_PERM_USER_WRITE},
        {"sd-read", MOS_PERM_SD_READ},
        {"microphone", MOS_PERM_MICROPHONE},
    };
    for (size_t i = 0; i < sizeof(kPermissions) / sizeof(kPermissions[0]); ++i) {
        if (strcmp(name, kPermissions[i].name) == 0) {
            *out = kPermissions[i].bit;
            return true;
        }
    }
    return false;
}

static int get_string(const mos_json_doc_t* doc, int32_t object, const char* key,
                      char* out, size_t cap, bool required, const char* what,
                      char* err, size_t errlen) {
    int32_t node = mos_json_member(doc, object, key);
    if (node < 0) {
        if (required) {
            char message[96];
            snprintf(message, sizeof(message), "manifest.%s is required", what);
            fail(err, errlen, message);
            return -1;
        }
        out[0] = '\0';
        return 0;
    }
    uint32_t len = 0;
    const char* text = mos_json_string(doc, node, &len);
    if (text == NULL || len == 0) {
        char message[96];
        snprintf(message, sizeof(message), "manifest.%s must be a non-empty string",
                 what);
        fail(err, errlen, message);
        return -1;
    }
    if (len >= cap) {
        char message[96];
        snprintf(message, sizeof(message), "manifest.%s is too long", what);
        fail(err, errlen, message);
        return -1;
    }
    memcpy(out, text, len);
    out[len] = '\0';
    return 0;
}

int mos_manifest_parse(const char* text, size_t len, mos_manifest_t* out,
                       char* err, size_t errlen) {
    if (text == NULL || out == NULL) {
        fail(err, errlen, "missing manifest");
        return -1;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->assets, sizeof(out->assets), "assets");
    mos_json_doc_t* doc = (mos_json_doc_t*)mos_rt_alloc(sizeof(mos_json_doc_t));
    if (doc == NULL) {
        fail(err, errlen, "no memory for manifest");
        return -1;
    }
    int result = -1;
    int32_t root = mos_json_parse(doc, text, len);
    if (root < 0) {
        fail(err, errlen, doc->error);
        goto done;
    }
    if (doc->nodes[root].type != MOS_JSON_OBJECT) {
        fail(err, errlen, "manifest is not an object");
        goto done;
    }
    int32_t node = mos_json_member(doc, root, "id");
    uint32_t id_len = 0;
    const char* id = mos_json_string(doc, node, &id_len);
    if (id == NULL || !mos_app_id_valid(id)) {
        fail(err, errlen, "invalid id (lowercase letter, then a-z0-9_- , 3-47)");
        goto done;
    }
    snprintf(out->id, sizeof(out->id), "%s", id);
    if (get_string(doc, root, "name", out->name, sizeof(out->name), true, "name",
                   err, errlen) != 0 ||
        get_string(doc, root, "version", out->version, sizeof(out->version), true,
                   "version", err, errlen) != 0 ||
        get_string(doc, root, "entry", out->entry, sizeof(out->entry), true, "entry",
                   err, errlen) != 0) {
        goto done;
    }
    /* nameEn is optional; fall back to name. */
    if (get_string(doc, root, "nameEn", out->name_en, sizeof(out->name_en), false,
                   "nameEn", err, errlen) != 0) {
        goto done;
    }
    if (out->name_en[0] == '\0') {
        snprintf(out->name_en, sizeof(out->name_en), "%s", out->name);
    }
    /* description/descriptionEn are optional; they feed the app picker. */
    if (get_string(doc, root, "description", out->description, sizeof(out->description),
                   false, "description", err, errlen) != 0 ||
        get_string(doc, root, "descriptionEn", out->description_en,
                   sizeof(out->description_en), false, "descriptionEn", err,
                   errlen) != 0) {
        goto done;
    }
    if (out->description_en[0] == '\0') {
        snprintf(out->description_en, sizeof(out->description_en), "%s", out->description);
    }
    if (!semver_valid(out->version)) {
        fail(err, errlen, "version must be major.minor.patch");
        goto done;
    }
    if (!mos_path_valid_rel(out->entry)) {
        fail(err, errlen, "entry must be a relative path inside the package");
        goto done;
    }
    node = mos_json_member(doc, root, "abiVersion");
    int64_t abi = 0;
    if (!mos_json_int(doc, node, &abi) || abi != MOS_ABI_VERSION) {
        fail(err, errlen, "abiVersion must be 2 for the Mos runtime");
        goto done;
    }
    out->abi_version = (uint32_t)abi;

    int32_t permissions = mos_json_member(doc, root, "permissions");
    if (permissions >= 0) {
        if (doc->nodes[permissions].type != MOS_JSON_ARRAY) {
            fail(err, errlen, "permissions must be an array");
            goto done;
        }
        for (int32_t item = mos_json_array_first(doc, permissions); item >= 0;
             item = mos_json_next(doc, item)) {
            uint32_t plen = 0;
            const char* name = mos_json_string(doc, item, &plen);
            uint32_t bit = 0;
            if (name == NULL || !permission_bit(name, &bit)) {
                fail(err, errlen, "unknown permission");
                goto done;
            }
            out->permissions |= bit;
        }
    }
    /* Optional handler declarations: an array of known intent action names.
     * Unknown/wrong-type declarations reject the manifest (never silently
     * ignored), so an older app with no declaration has intents == 0 and is
     * never assumed to handle intents. */
    int32_t handlers = mos_json_member(doc, root, "intents");
    if (handlers >= 0) {
        if (doc->nodes[handlers].type != MOS_JSON_ARRAY) {
            fail(err, errlen, "intents must be an array");
            goto done;
        }
        for (int32_t item = mos_json_array_first(doc, handlers); item >= 0;
             item = mos_json_next(doc, item)) {
            uint32_t hlen = 0;
            const char* name = mos_json_string(doc, item, &hlen);
            uint32_t action = 0;
            if (name == NULL || hlen == 0 ||
                !mos_intents_action_from_name(name, &action)) {
                fail(err, errlen, "unknown intent handler declaration");
                goto done;
            }
            const uint32_t bit = mos_intents_action_bit(action);
            if (bit != 0 && (out->intents & bit) != 0) {
                fail(err, errlen, "duplicate intent handler declaration");
                goto done;
            }
            out->intents |= bit;
        }
    }
    if (get_string(doc, root, "assets", out->assets, sizeof(out->assets), false,
                   "assets", err, errlen) != 0) {
        goto done;
    }
    if (out->assets[0] == '\0') {
        snprintf(out->assets, sizeof(out->assets), "assets");
    }
    if (!mos_path_valid_rel(out->assets)) {
        fail(err, errlen, "assets must be a relative path");
        goto done;
    }
    node = mos_json_member(doc, root, "size");
    if (node >= 0) {
        int64_t size = 0;
        if (!mos_json_int(doc, node, &size) || size <= 0 ||
            size > (int64_t)MOS_RT_MAX_ELF) {
            fail(err, errlen, "manifest.size is invalid");
            goto done;
        }
        out->has_size = true;
        out->size = size;
    }
    node = mos_json_member(doc, root, "sha256");
    if (node >= 0) {
        uint32_t slen = 0;
        const char* sha = mos_json_string(doc, node, &slen);
        if (sha == NULL || !hex_digest_valid(sha)) {
            fail(err, errlen, "manifest.sha256 is invalid");
            goto done;
        }
        for (int i = 0; i < 64; ++i) {
            char c = sha[i];
            if (c >= 'A' && c <= 'F') {
                c = (char)(c - 'A' + 'a');
            }
            out->sha256[i] = c;
        }
        out->sha256[64] = '\0';
        out->has_sha256 = true;
    }
    result = 0;
done:
    mos_rt_free(doc);
    return result;
}

int mos_manifest_read(const char* path, mos_manifest_t* out, char* err, size_t errlen) {
    if (path == NULL || out == NULL) {
        fail(err, errlen, "no manifest path");
        return -1;
    }
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        fail(err, errlen, "manifest.json is missing");
        return -1;
    }
    char* buffer = (char*)mos_rt_alloc(MOS_RT_MAX_MANIFEST + 1);
    if (buffer == NULL) {
        fclose(file);
        fail(err, errlen, "no memory for manifest");
        return -1;
    }
    size_t len = fread(buffer, 1, MOS_RT_MAX_MANIFEST, file);
    int extra = fgetc(file);
    fclose(file);
    int result = -1;
    if (extra != EOF) {
        fail(err, errlen, "manifest.json is too large");
        goto done;
    }
    buffer[len] = '\0';
    result = mos_manifest_parse(buffer, len, out, err, errlen);
done:
    mos_rt_free(buffer);
    return result;
}
