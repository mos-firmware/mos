/* .mospkg install/uninstall: verify, unpack to a temp dir, swap atomically. */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mos_hash.h"
#include "mos_rt.h"
#include "mos_secrets.h"
#include "mos_zip.h"

/* Long enough for /sdcard + metalio/e-ink/... and an app id; kept small
 * because install_inner puts several of these on the stack and it can be
 * called from the main task (3.5 KB by default). */
#define PKG_PATH_MAX 256

static void fail(char* err, size_t errlen, const char* message) {
    if (err != NULL && errlen > 0) {
        snprintf(err, errlen, "%s", message);
    }
}

static bool write_all(const char* path, const void* data, size_t size, char* err,
                      size_t errlen) {
    FILE* file = fopen(path, "wb");
    if (file == NULL) {
        fail(err, errlen, "cannot create a package file");
        return false;
    }
    bool ok = true;
    if (size > 0 && fwrite(data, 1, size, file) != size) {
        ok = false;
    }
    if (ok && fflush(file) != 0) {
        ok = false;
    }
    if (ok) {
        fsync(fileno(file));
    }
    if (fclose(file) != 0) {
        ok = false;
    }
    if (!ok) {
        fail(err, errlen, "cannot write a package file");
        unlink(path);
    }
    return ok;
}

static bool make_parent(const char* path) {
    char buffer[PKG_PATH_MAX];
    snprintf(buffer, sizeof(buffer), "%s", path);
    char* slash = strrchr(buffer, '/');
    if (slash == NULL) {
        return true;
    }
    *slash = '\0';
    return buffer[0] != '\0' ? mos_mkdir_p(buffer) : true;
}

static int copy_entry(mos_zip_t* zip, int index, const char* destination,
                      size_t* total, char* err, size_t errlen) {
    uint32_t size = mos_zip_size(zip, index);
    if (size > MOS_RT_MAX_PACKAGE_BYTES ||
        *total + size > MOS_RT_MAX_PACKAGE_BYTES) {
        fail(err, errlen, "package contents are too large");
        return MOS_ERR_INVALID;
    }
    *total += size;
    uint8_t* buffer = (uint8_t*)mos_rt_alloc(size > 0 ? size : 1);
    if (buffer == NULL) {
        fail(err, errlen, "no memory to unpack an entry");
        return MOS_ERR_NOMEM;
    }
    int read = mos_zip_read(zip, index, buffer, size, err, errlen);
    if (read < 0) {
        mos_rt_free(buffer);
        return MOS_ERR_INVALID;
    }
    if (!make_parent(destination) || !write_all(destination, buffer, (size_t)read, err, errlen)) {
        mos_rt_free(buffer);
        return MOS_ERR_IO;
    }
    mos_rt_free(buffer);
    return MOS_OK;
}

static bool next_free_name(const char* apps_root, const char* prefix, const char* id,
                           char* out, size_t cap) {
    for (int i = 0; i < 100; ++i) {
        if (!mos_path_join(out, cap, apps_root, "")) {
            return false;
        }
        size_t used = strlen(out);
        int n = snprintf(out + used, cap - used, "/.%s.%s.%d", prefix, id, i);
        if (n <= 0 || (size_t)n >= cap - used) {
            return false;
        }
        struct stat st;
        if (stat(out, &st) != 0) {
            return true;
        }
    }
    return false;
}

static int install_inner(const char* rel_path, char* err, size_t errlen) {
    char package_path[PKG_PATH_MAX];
    if (!mos_path_join(package_path, sizeof(package_path), mos_rt_sd_root(), rel_path)) {
        fail(err, errlen, "package path is too long");
        return MOS_ERR_INVALID;
    }
    mos_zip_t* zip = NULL;
    if (mos_zip_open(package_path, &zip, err, errlen) != 0) {
        return MOS_ERR_INVALID;
    }
    int result = MOS_ERR_INVALID;
    mos_manifest_t manifest;
    memset(&manifest, 0, sizeof(manifest));
    uint8_t* manifest_text = NULL;
    uint8_t* elf_data = NULL;
    char temp_dir[PKG_PATH_MAX] = {0};
    bool temp_active = false;
    char app_root[PKG_PATH_MAX] = {0};
    char backup_dir[PKG_PATH_MAX] = {0};
    bool backup_active = false;
    char data_from[PKG_PATH_MAX] = {0};
    char data_to[PKG_PATH_MAX] = {0};
    bool data_moved = false;

    int manifest_index = mos_zip_find(zip, "manifest.json");
    if (manifest_index < 0) {
        fail(err, errlen, "package has no manifest.json");
        goto done;
    }
    uint32_t manifest_size = mos_zip_size(zip, manifest_index);
    if (manifest_size == 0 || manifest_size > MOS_RT_MAX_MANIFEST) {
        fail(err, errlen, "manifest.json size is invalid");
        goto done;
    }
    manifest_text = (uint8_t*)mos_rt_alloc(manifest_size + 1);
    if (manifest_text == NULL) {
        fail(err, errlen, "no memory for the manifest");
        result = MOS_ERR_NOMEM;
        goto done;
    }
    int read = mos_zip_read(zip, manifest_index, manifest_text, manifest_size, err,
                            errlen);
    if (read < 0) {
        goto done;
    }
    size_t manifest_len = (size_t)read;
    manifest_text[read] = '\0';
    if (mos_manifest_parse((const char*)manifest_text, manifest_len, &manifest, err,
                           errlen) != 0) {
        goto done;
    }
    if (!manifest.has_size || !manifest.has_sha256) {
        fail(err, errlen, "package manifest has no size/sha256 (run mospkg.py pack)");
        goto done;
    }
    int entry_index = mos_zip_find(zip, manifest.entry);
    if (entry_index < 0) {
        fail(err, errlen, "package is missing the entry binary");
        goto done;
    }
    if (mos_zip_size(zip, entry_index) != manifest.size ||
        manifest.size <= 0 || manifest.size > (int64_t)MOS_RT_MAX_ELF) {
        fail(err, errlen, "entry binary size does not match the manifest");
        goto done;
    }
    elf_data = (uint8_t*)mos_rt_alloc((size_t)manifest.size);
    if (elf_data == NULL) {
        fail(err, errlen, "no memory for the entry binary");
        result = MOS_ERR_NOMEM;
        goto done;
    }
    read = mos_zip_read(zip, entry_index, elf_data, (size_t)manifest.size, err, errlen);
    if (read < 0) {
        goto done;
    }
    if ((size_t)read != (size_t)manifest.size) {
        fail(err, errlen, "entry binary is truncated");
        goto done;
    }
    if (memcmp(elf_data, "\x7f" "ELF", 4) != 0) {
        fail(err, errlen, "entry binary is not an ELF file");
        goto done;
    }
    mos_sha256_t* sha = mos_sha256_new();
    if (sha == NULL) {
        fail(err, errlen, "no memory for SHA-256");
        result = MOS_ERR_NOMEM;
        goto done;
    }
    uint8_t digest[32];
    char digest_hex[65];
    mos_sha256_update(sha, elf_data, (size_t)manifest.size);
    mos_sha256_final(sha, digest);
    mos_sha256_free(sha);
    mos_sha256_hex(digest, digest_hex);
    if (strcmp(digest_hex, manifest.sha256) != 0) {
        fail(err, errlen, "entry binary SHA-256 does not match the manifest");
        goto done;
    }

    char apps_root[256];
    mos_apps_root_path(apps_root, sizeof(apps_root));
    if (apps_root[0] == '\0' || !mos_mkdir_p(apps_root)) {
        fail(err, errlen, "cannot create the apps directory");
        result = MOS_ERR_IO;
        goto done;
    }
    if (!next_free_name(apps_root, "tmp", manifest.id, temp_dir, sizeof(temp_dir)) ||
        mkdir(temp_dir, 0777) != 0) {
        fail(err, errlen, "cannot create the staging directory");
        result = MOS_ERR_IO;
        goto done;
    }
    temp_active = true;
    if (!mos_path_join(app_root, sizeof(app_root), apps_root, manifest.id)) {
        fail(err, errlen, "app path is too long");
        goto done;
    }

    char target[PKG_PATH_MAX];
    if (!mos_path_join(target, sizeof(target), temp_dir, "manifest.json")) {
        fail(err, errlen, "manifest path is too long");
        goto done;
    }
    if (!write_all(target, manifest_text, manifest_len, err, errlen)) {
        result = MOS_ERR_IO;
        goto done;
    }
    if (!mos_path_join(target, sizeof(target), temp_dir, manifest.entry)) {
        fail(err, errlen, "entry path is too long");
        goto done;
    }
    if (!make_parent(target) ||
        !write_all(target, elf_data, (size_t)manifest.size, err, errlen)) {
        result = MOS_ERR_IO;
        goto done;
    }

    size_t total = (size_t)manifest.size + manifest_len;
    size_t assets_len = strlen(manifest.assets);
    for (int i = 0; i < mos_zip_count(zip); ++i) {
        if (i == manifest_index || i == entry_index) {
            continue;
        }
        const char* name = mos_zip_name(zip, i);
        if (name == NULL) {
            continue;
        }
        bool is_icon = strcmp(name, "icon.png") == 0;
        bool is_asset = strncmp(name, manifest.assets, assets_len) == 0 &&
                        name[assets_len] == '/' && name[assets_len + 1] != '\0';
        if (!is_icon && !is_asset) {
            RT_LOGW("operation=install stage=entry name=%s result=skipped", name);
            continue;
        }
        if (name[strlen(name) - 1] == '/') {
            continue; /* directory marker */
        }
        if (!mos_path_join(target, sizeof(target), temp_dir, name)) {
            fail(err, errlen, "package entry path is too long");
            goto done;
        }
        int rc = copy_entry(zip, i, target, &total, err, errlen);
        if (rc != MOS_OK) {
            result = rc;
            goto done;
        }
    }

    /* Mark explicit installs so the minimal profile can show apps the user
     * chose to add while still hiding stale directories on the card. */
    char marker[PKG_PATH_MAX];
    if (!mos_path_join(marker, sizeof(marker), temp_dir, MOS_RT_ENABLED_MARKER) ||
        !write_all(marker, "", 0, err, errlen)) {
        RT_LOGW("operation=install app=%s stage=marker result=failed", manifest.id);
    }

    /* Keep the previous version's data directory. */
    struct stat st;
    if (stat(app_root, &st) == 0 && S_ISDIR(st.st_mode)) {
        if (mos_path_join(data_from, sizeof(data_from), app_root, MOS_RT_DATA_SUBDIR) &&
            mos_path_join(data_to, sizeof(data_to), temp_dir, MOS_RT_DATA_SUBDIR) &&
            mos_dir_exists(data_from)) {
            if (rename(data_from, data_to) != 0) {
                fail(err, errlen, "cannot move the app data directory");
                result = MOS_ERR_IO;
                goto done;
            }
            data_moved = true;
        }
        if (!next_free_name(apps_root, "old", manifest.id, backup_dir,
                            sizeof(backup_dir)) ||
            rename(app_root, backup_dir) != 0) {
            fail(err, errlen, "cannot move the installed app aside");
            result = MOS_ERR_IO;
            goto done;
        }
        backup_active = true;
    }
    if (rename(temp_dir, app_root) != 0) {
        fail(err, errlen, "cannot activate the new install");
        result = MOS_ERR_IO;
        goto done;
    }
    temp_active = false;
    if (backup_active) {
        mos_rm_rf(backup_dir);
        backup_active = false;
    }
    mos_registry_scan();
    RT_LOGI("operation=install app=%s version=%s result=ok", manifest.id,
            manifest.version);
    result = MOS_OK;

done:
    if (backup_active) {
        if (rename(backup_dir, app_root) == 0) {
            backup_active = false;
        } else {
            RT_LOGE("operation=install stage=rollback backup=%s result=retained", backup_dir);
        }
    }
    if (data_moved && temp_active) {
        if (!backup_active && rename(data_to, data_from) == 0) {
            data_moved = false;
        } else {
            RT_LOGE("operation=install stage=rollback data=%s result=retained", data_to);
        }
    }
    /* Never remove staging while it holds the only copy of app data. */
    if (temp_active && !data_moved) {
        mos_rm_rf(temp_dir);
    }
    if (manifest_text != NULL) {
        mos_rt_free(manifest_text);
    }
    if (elf_data != NULL) {
        mos_rt_free(elf_data);
    }
    mos_zip_close(zip);
    if (result != MOS_OK) {
        RT_LOGE("operation=install stage=unpack result=%s", err != NULL ? err : "failed");
    }
    return result;
}

int mos_pkg_install(const char* rel_path, char* err, size_t errlen) {
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    if (!mos_path_valid_rel(rel_path)) {
        fail(err, errlen, "package path must be relative to the SD root");
        RT_LOGE("operation=install stage=validate result=bad_path");
        return MOS_ERR_INVALID;
    }
    return install_inner(rel_path, err, errlen);
}

int mos_pkg_remove(const char* id, bool keep_data, char* err, size_t errlen) {
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    if (!mos_app_id_valid(id)) {
        fail(err, errlen, "invalid app id");
        RT_LOGE("operation=remove stage=validate result=bad_id");
        return MOS_ERR_INVALID;
    }
    char app_root[PKG_PATH_MAX];
    mos_app_root_path(app_root, sizeof(app_root), id);
    if (app_root[0] == '\0' || !mos_dir_exists(app_root)) {
        fail(err, errlen, "app is not installed");
        RT_LOGE("operation=remove app=%s result=missing", id);
        return MOS_ERR_INVALID;
    }
    bool remove_failed = false;
    if (keep_data) {
        DIR* dir = opendir(app_root);
        if (dir == NULL) {
            fail(err, errlen, "cannot open the app directory");
            RT_LOGE("operation=remove app=%s result=io", id);
            mos_registry_scan();
            return MOS_ERR_IO;
        }
        struct dirent* entry = NULL;
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 ||
                strcmp(entry->d_name, MOS_RT_DATA_SUBDIR) == 0) {
                continue;
            }
            char child[PKG_PATH_MAX];
            if (!mos_path_join(child, sizeof(child), app_root, entry->d_name) ||
                mos_rm_rf(child) != 0) {
                RT_LOGE("operation=remove app=%s asset=%s result=io", id, entry->d_name);
                remove_failed = true;
            }
        }
        closedir(dir);
    } else if (mos_rm_rf(app_root) != 0) {
        fail(err, errlen, "cannot remove the app directory");
        RT_LOGE("operation=remove app=%s result=io", id);
        mos_registry_scan();
        return MOS_ERR_IO;
    }
    if (remove_failed) {
        fail(err, errlen, "cannot remove all app files");
        RT_LOGE("operation=remove app=%s keep_data=%d result=io", id, keep_data ? 1 : 0);
        mos_registry_scan();
        return MOS_ERR_IO;
    }
    /* Keep the data directory afterwards so a reinstall finds it. */
    if (keep_data) {
        char data[PKG_PATH_MAX];
        mos_app_data_path(data, sizeof(data), id);
        if (data[0] == '\0' || !mos_mkdir_p(data)) {
            fail(err, errlen, "cannot preserve the app data directory");
            RT_LOGE("operation=remove app=%s keep_data=1 result=io", id);
            mos_registry_scan();
            return MOS_ERR_IO;
        }
    } else {
        /* Uninstall without data means the credentials go too. */
        mos_secrets_erase_app(id);
    }
    mos_registry_scan();
    RT_LOGI("operation=remove app=%s keep_data=%d result=ok", id, keep_data ? 1 : 0);
    return MOS_OK;
}
