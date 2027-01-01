/* Registry: scan metalio/e-ink/apps/<id>/manifest.json into app records. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "mos_rt.h"
#include "mos_placement.h"

static MOS_PSRAM_BSS mos_app_record_t s_apps[MOS_RT_MAX_APPS];
static int s_count;

static int compare_ids(const void* a, const void* b) {
    const mos_app_record_t* left = (const mos_app_record_t*)a;
    const mos_app_record_t* right = (const mos_app_record_t*)b;
    return strcmp(left->info.id, right->info.id);
}

static void display_name(const mos_manifest_t* manifest, char* out, size_t cap) {
    const char* language = mos_rt_language();
    bool chinese = language != NULL && language[0] == 'z' && language[1] == 'h';
    const char* text = chinese ? manifest->name : manifest->name_en;
    if (text == NULL || text[0] == '\0') {
        text = manifest->name;
    }
    size_t len = strlen(text);
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(out, text, len);
    out[len] = '\0';
}

int mos_registry_scan(void) {
    s_count = 0;
    char apps_root[256];
    mos_apps_root_path(apps_root, sizeof(apps_root));
    if (apps_root[0] == '\0') {
        RT_LOGE("operation=registry stage=path result=invalid_root");
        return 0;
    }
    DIR* dir = opendir(apps_root);
    if (dir == NULL) {
        RT_LOGW("operation=registry stage=open path=%s result=missing", apps_root);
        return 0;
    }
    struct dirent* entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        if (!mos_app_id_valid(entry->d_name)) {
            RT_LOGE("operation=registry stage=id app=%s result=invalid", entry->d_name);
            continue;
        }
        if (s_count >= MOS_RT_MAX_APPS) {
            RT_LOGW("operation=registry stage=scan result=full");
            break;
        }
        char app_root[256];
        if (!mos_path_join(app_root, sizeof(app_root), apps_root, entry->d_name)) {
            continue;
        }
#ifdef MOS_MINIMAL
        /* Leave unrelated installations and their data untouched on the card.
         * The offline baseline stays visible; an app installed through the
         * package installer (for example from Add app) carries .enabled. */
        if (strcmp(entry->d_name, "calculator") && strcmp(entry->d_name, "timer")) {
            char enabled[300];
            struct stat marker;
            if (!mos_path_join(enabled, sizeof(enabled), app_root,
                               MOS_RT_ENABLED_MARKER) ||
                stat(enabled, &marker) != 0) {
                continue;
            }
        }
#endif
        struct stat st;
        if (stat(app_root, &st) != 0 || !S_ISDIR(st.st_mode)) {
            continue;
        }
        char manifest_path[256];
        if (!mos_path_join(manifest_path, sizeof(manifest_path), app_root,
                           "manifest.json")) {
            continue;
        }
        mos_manifest_t manifest;
        char err[96] = {0};
        if (mos_manifest_read(manifest_path, &manifest, err, sizeof(err)) != 0) {
            RT_LOGE("operation=registry stage=manifest app=%s result=%s",
                    entry->d_name, err);
            continue;
        }
        if (strcmp(manifest.id, entry->d_name) != 0) {
            RT_LOGE("operation=registry stage=manifest app=%s result=id_mismatch",
                    entry->d_name);
            continue;
        }
        char binary_path[300];
        if (!mos_path_join(binary_path, sizeof(binary_path), app_root, manifest.entry)) {
            RT_LOGE("operation=registry stage=entry app=%s result=path", entry->d_name);
            continue;
        }
        memset(&st, 0, sizeof(st));
        if (stat(binary_path, &st) != 0 || !S_ISREG(st.st_mode)) {
            RT_LOGE("operation=registry stage=entry app=%s result=missing",
                    entry->d_name);
            continue;
        }
        mos_app_record_t* record = &s_apps[s_count++];
        memset(record, 0, sizeof(*record));
        snprintf(record->info.id, sizeof(record->info.id), "%s", manifest.id);
        display_name(&manifest, record->info.name, sizeof(record->info.name));
        snprintf(record->info.version, sizeof(record->info.version), "%s",
                 manifest.version);
        record->info.size = st.st_size > 0 ? (uint32_t)st.st_size : 0;
        record->info.running = false;
        record->permissions = manifest.permissions;
        record->intents = manifest.intents;
        snprintf(record->entry, sizeof(record->entry), "%s", manifest.entry);
        RT_LOGI("operation=registry stage=add app=%s version=%s size=%u",
                record->info.id, record->info.version, (unsigned)record->info.size);
    }
    closedir(dir);
    qsort(s_apps, (size_t)s_count, sizeof(s_apps[0]), compare_ids);
    RT_LOGI("operation=registry stage=done apps=%d", s_count);
    return s_count;
}

int mos_registry_count(void) {
    return s_count;
}

const mos_app_record_t* mos_registry_at(int32_t index) {
    if (index < 0 || index >= s_count) {
        return NULL;
    }
    return &s_apps[index];
}

const mos_app_record_t* mos_registry_find(const char* id) {
    if (id == NULL) {
        return NULL;
    }
    for (int i = 0; i < s_count; ++i) {
        if (strcmp(s_apps[i].info.id, id) == 0) {
            return &s_apps[i];
        }
    }
    return NULL;
}
