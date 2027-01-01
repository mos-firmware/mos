/* Local app catalog: packages under metalio/e-ink/catalog on the SD card.
 * The shell's Add app picker lists these before installing one via
 * mos_app_install_start(). Remote catalog support can fill the same folder or
 * replace this source later. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mos_rt.h"
#include "mos_zip.h"

static void set_err(char* err, size_t errlen, const char* message) {
    if (err != NULL && errlen > 0) {
        snprintf(err, errlen, "%s", message);
    }
}

static bool chinese_language(void) {
    const char* language = mos_rt_language();
    return language != NULL && language[0] == 'z' && language[1] == 'h';
}

static bool read_package_manifest(const char* path, mos_manifest_t* out, char* err,
                                  size_t errlen) {
    mos_zip_t* zip = NULL;
    if (mos_zip_open(path, &zip, err, errlen) != 0) {
        return false;
    }
    const int index = mos_zip_find(zip, "manifest.json");
    const uint32_t size = index >= 0 ? mos_zip_size(zip, index) : 0;
    if (index < 0 || size == 0 || size > MOS_RT_MAX_MANIFEST) {
        set_err(err, errlen, "package has no valid manifest");
        mos_zip_close(zip);
        return false;
    }
    uint8_t* text = (uint8_t*)mos_rt_alloc(size + 1);
    if (text == NULL) {
        set_err(err, errlen, "no memory for manifest");
        mos_zip_close(zip);
        return false;
    }
    const int read = mos_zip_read(zip, index, text, size, err, errlen);
    mos_zip_close(zip);
    if (read < 0) {
        mos_rt_free(text);
        return false;
    }
    text[read] = '\0';
    const bool ok =
        mos_manifest_parse((const char*)text, (size_t)read, out, err, errlen) == 0;
    mos_rt_free(text);
    return ok;
}

static int compare_items(const void* left, const void* right) {
    const mos_catalog_item_t* a = (const mos_catalog_item_t*)left;
    const mos_catalog_item_t* b = (const mos_catalog_item_t*)right;
    return strcmp(a->id, b->id);
}

int mos_catalog_scan(mos_catalog_item_t* out, int cap) {
    if (out == NULL || cap <= 0) {
        return 0;
    }
    memset(out, 0, sizeof(*out) * (size_t)cap);
    char root[256];
    mos_catalog_root_path(root, sizeof(root));
    if (root[0] == '\0') {
        return 0;
    }
    DIR* dir = opendir(root);
    if (dir == NULL) {
        return 0;
    }
    const bool chinese = chinese_language();
    int count = 0;
    struct dirent* entry = NULL;
    while (count < cap && (entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        const char* dot = strrchr(entry->d_name, '.');
        if (dot == NULL || strcmp(dot, ".mospkg") != 0) {
            continue;
        }
        if (!mos_path_valid_rel(entry->d_name)) {
            RT_LOGW("operation=catalog stage=name file=%s result=invalid", entry->d_name);
            continue;
        }
        char rel[192];
        if (snprintf(rel, sizeof(rel), "%s/%s", MOS_RT_CATALOG_SUBDIR,
                     entry->d_name) >= (int)sizeof(rel)) {
            continue;
        }
        char path[256];
        if (!mos_path_join(path, sizeof(path), mos_rt_sd_root(), rel)) {
            continue;
        }
        mos_manifest_t manifest;
        char err[64] = {0};
        if (!read_package_manifest(path, &manifest, err, sizeof(err))) {
            RT_LOGW("operation=catalog stage=manifest file=%s result=%s", entry->d_name,
                    err[0] ? err : "invalid");
            continue;
        }
        if (!manifest.has_size || !manifest.has_sha256) {
            RT_LOGW("operation=catalog stage=manifest file=%s result=incomplete",
                    entry->d_name);
            continue;
        }
        mos_catalog_item_t* item = &out[count];
        snprintf(item->id, sizeof(item->id), "%s", manifest.id);
        const char* name = chinese ? manifest.name : manifest.name_en;
        if (name == NULL || name[0] == '\0') {
            name = manifest.name;
        }
        snprintf(item->name, sizeof(item->name), "%.*s",
                 (int)(sizeof(item->name) - 1), name);
        const char* description =
            chinese ? manifest.description : manifest.description_en;
        if (description == NULL || description[0] == '\0') {
            description = manifest.description;
        }
        snprintf(item->description, sizeof(item->description), "%.*s",
                 (int)(sizeof(item->description) - 1), description);
        snprintf(item->version, sizeof(item->version), "%s", manifest.version);
        snprintf(item->path, sizeof(item->path), "%s", rel);
        const mos_app_record_t* record = mos_registry_find(manifest.id);
        item->installed = record != NULL;
        if (record != NULL) {
            snprintf(item->installed_version, sizeof(item->installed_version), "%s",
                     record->info.version);
        }
        ++count;
    }
    closedir(dir);
    if (count > 1) {
        qsort(out, (size_t)count, sizeof(out[0]), compare_items);
    }
    return count;
}
