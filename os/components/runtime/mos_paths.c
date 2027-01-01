/* App-scoped path rules and the small filesystem helpers the runtime needs. */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mos_rt.h"
#include "mos_storage_replace.h"

#define MOS_RT_PATH_MAX 512

bool mos_path_valid_rel(const char* path) {
    if (path == NULL) {
        return false;
    }
    size_t len = strlen(path);
    if (len == 0 || len > 200) {
        return false;
    }
    if (path[0] == '/' || path[0] == '\\' || path[0] == ':') {
        return false;
    }
    const char* segment = path;
    for (size_t i = 0; i <= len; ++i) {
        char c = path[i];
        if (c == '/' || c == '\0') {
            size_t seg_len = (size_t)(&path[i] - segment);
            if (seg_len == 0) {
                return false; /* empty segment: "//" or trailing slash */
            }
            if ((seg_len == 1 && segment[0] == '.') ||
                (seg_len == 2 && segment[0] == '.' && segment[1] == '.')) {
                return false;
            }
            segment = &path[i + 1];
            continue;
        }
        if (c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|' || (unsigned char)c < 0x20) {
            return false;
        }
    }
    return true;
}

bool mos_path_join(char* out, size_t cap, const char* root, const char* rel) {
    if (out == NULL || cap == 0 || root == NULL) {
        return false;
    }
    size_t root_len = strlen(root);
    bool slash = root_len > 0 && root[root_len - 1] == '/';
    int n;
    if (rel == NULL || rel[0] == '\0') {
        n = snprintf(out, cap, "%s", root);
    } else {
        n = snprintf(out, cap, slash ? "%s%s" : "%s/%s", root, rel);
    }
    return n > 0 && (size_t)n < cap;
}

bool mos_path_contained_host(const char* root, const char* full) {
    if (root == NULL || full == NULL || root[0] == '\0') {
        return false;
    }
    size_t root_len = strlen(root);
    while (root_len > 1 && root[root_len - 1] == '/') {
        --root_len;
    }
    if (strncmp(full, root, root_len) != 0 ||
        (full[root_len] != '\0' && full[root_len] != '/')) {
        return false;
    }
#ifdef MOS_RT_HOST
    /* Walk each existing component below root with lstat: a symlink anywhere
     * in the path could escape the user/app area on the POSIX host. */
    char current[MOS_RT_PATH_MAX];
    int initial = snprintf(current, sizeof(current), "%.*s", (int)root_len, root);
    if (initial <= 0 || (size_t)initial >= sizeof(current)) {
        return false;
    }
    struct stat st;
    if (lstat(current, &st) == 0 && S_ISLNK(st.st_mode)) {
        return false;
    }
    const char* p = full + root_len;
    while (*p == '/') {
        ++p;
    }
    while (*p != '\0') {
        const char* slash = strchr(p, '/');
        size_t seg_len = slash != NULL ? (size_t)(slash - p) : strlen(p);
        size_t cur_len = strlen(current);
        if (cur_len + 1 + seg_len >= sizeof(current)) {
            return false;
        }
        current[cur_len] = '/';
        memcpy(current + cur_len + 1, p, seg_len);
        current[cur_len + 1 + seg_len] = '\0';
        if (lstat(current, &st) == 0) {
            if (S_ISLNK(st.st_mode)) {
                return false;
            }
        } else if (errno == ENOENT || errno == ENOTDIR) {
            break; /* remaining components do not exist yet */
        } else {
            return false;
        }
        if (slash == NULL) {
            break;
        }
        p = slash + 1;
    }
#endif
    return true;
}

bool mos_mkdir_p(const char* path) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }
    char buffer[MOS_RT_PATH_MAX];
    if (strlen(path) >= sizeof(buffer)) {
        return false;
    }
    snprintf(buffer, sizeof(buffer), "%s", path);
    for (char* p = buffer + 1; *p != '\0'; ++p) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        if (mkdir(buffer, 0777) != 0 && errno != EEXIST) {
            /* The SD mount point is not a directory we may create: FatFS
             * rejects mkdir("/sdcard") with EINVAL. Treat only that exact
             * path as already present, never any other failure. */
            const char* root = mos_rt_sd_root();
            const bool mount_point = strcmp(buffer, root) == 0 && errno == EINVAL;
            if (!mount_point) {
                *p = '/';
                return false;
            }
        }
        *p = '/';
    }
    if (mkdir(buffer, 0777) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

bool mos_dir_exists(const char* path) {
    struct stat st;
    if (path == NULL || stat(path, &st) != 0) {
        return false;
    }
    return S_ISDIR(st.st_mode);
}

static int rm_rf_depth(const char* path, int depth) {
    if (depth > 16) {
        RT_LOGE("operation=remove stage=recurse path=%s result=too_deep", path);
        return -1;
    }
    struct stat st;
    /* VFS exposes stat() but not lstat() in this IDF; there are no symlinks on
     * FAT anyway, so stat() is the same walk. */
    if (stat(path, &st) != 0) {
        return errno == ENOENT ? 0 : -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path) == 0 ? 0 : -1;
    }
    DIR* dir = opendir(path);
    if (dir == NULL) {
        return -1;
    }
    int result = 0;
    struct dirent* entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        char child[MOS_RT_PATH_MAX];
        if (!mos_path_join(child, sizeof(child), path, entry->d_name)) {
            result = -1;
            continue;
        }
        if (rm_rf_depth(child, depth + 1) != 0) {
            result = -1;
        }
    }
    closedir(dir);
    if (rmdir(path) != 0) {
        result = -1;
    }
    return result;
}

int mos_rm_rf(const char* path) {
    if (path == NULL || path[0] == '\0') {
        return -1;
    }
    return rm_rf_depth(path, 0);
}

void mos_apps_root_path(char* out, size_t cap) {
    char rel[64];
    snprintf(rel, sizeof(rel), "%s", MOS_RT_APPS_SUBDIR);
    if (!mos_path_join(out, cap, mos_rt_sd_root(), rel)) {
        out[0] = '\0';
    }
}

void mos_catalog_root_path(char* out, size_t cap) {
    if (!mos_path_join(out, cap, mos_rt_sd_root(), MOS_RT_CATALOG_SUBDIR)) {
        out[0] = '\0';
    }
}

void mos_app_root_path(char* out, size_t cap, const char* id) {
    char root[256];
    mos_apps_root_path(root, sizeof(root));
    if (!mos_path_join(out, cap, root, id)) {
        out[0] = '\0';
    }
}

void mos_app_data_path(char* out, size_t cap, const char* id) {
    char root[256];
    mos_app_root_path(root, sizeof(root), id);
    if (!mos_path_join(out, cap, root, MOS_RT_DATA_SUBDIR)) {
        out[0] = '\0';
    }
}

void mos_shared_root_path(char* out, size_t cap) {
    if (!mos_path_join(out, cap, mos_rt_sd_root(), MOS_RT_SHARED_SUBDIR)) {
        out[0] = '\0';
    }
}

/* ------------------------------------------------------------ user area */

void mos_user_root_path(char* out, size_t cap) {
    if (!mos_path_join(out, cap, mos_rt_sd_root(), MOS_RT_USER_SUBDIR)) {
        out[0] = '\0';
        return;
    }
#ifdef MOS_STORAGE_REPLACE_EMU_DIAG
    /* Opt-in diagnostic boot hook: this runs after the SD mount during
     * mos_runtime_init() root setup, on the real FAT wrapper paths. The
     * diagnostic is idempotent and compiled out of release builds. */
    mos_storage_replace_emulator_diag();
#endif
}

bool mos_path_user_prefix(const char* path, const char** rest) {
    if (path == NULL || strncmp(path, "user", 4) != 0) {
        return false;
    }
    if (path[4] == '\0' || path[4] == '/') {
        if (rest != NULL) {
            *rest = path + (path[4] == '/' ? 5 : 4);
        }
        return true;
    }
    return false; /* "users/...", "userdata/..." stay app-relative */
}

bool mos_path_user_resolve(char* out, size_t cap, const char* path, bool allow_root) {
    const char* rest = NULL;
    if (!mos_path_user_prefix(path, &rest)) {
        return false;
    }
    if (rest[0] == '\0') {
        if (path[4] == '/') {
            return false; /* "user/" is not the root form; use "user" */
        }
        if (!allow_root) {
            return false; /* a file path cannot be the area root */
        }
    } else if (!mos_path_valid_rel(rest)) {
        /* no "..", no absolute remainder, no '\\', no NUL-hidden bytes */
        return false;
    }
    char root[MOS_RT_PATH_MAX];
    mos_user_root_path(root, sizeof(root));
    if (root[0] == '\0' || !mos_path_join(out, cap, root, rest)) {
        return false;
    }
    /* Defence in depth: even with a valid relative part, the joined path must
     * still sit inside the area. (ESP32 VFS has no symlinks; this also catches
     * a root-path truncation or a future resolver change.) */
    size_t root_len = strlen(root);
    if (strncmp(out, root, root_len) != 0 ||
        (out[root_len] != '\0' && out[root_len] != '/')) {
        return false;
    }
    return true;
}

bool mos_user_access(uint32_t permissions, bool write) {
    if (write) {
        return (permissions & MOS_PERM_USER_WRITE) != 0;
    }
    return (permissions & (MOS_PERM_USER_READ | MOS_PERM_USER_WRITE)) != 0;
}

/* ----------------------------------------------------------- whole-card */

bool mos_path_sd_prefix(const char* path, const char** rest) {
    if (path == NULL || strncmp(path, "sd", 2) != 0) {
        return false;
    }
    if (path[2] == '\0' || path[2] == '/') {
        if (rest != NULL) {
            *rest = path + (path[2] == '/' ? 3 : 2);
        }
        return true;
    }
    return false; /* "sdcard", "sdx/..." stay app-relative */
}

bool mos_path_sd_resolve(char* out, size_t cap, const char* path, bool allow_root) {
    const char* rest = NULL;
    if (!mos_path_sd_prefix(path, &rest)) {
        return false;
    }
    if (rest[0] == '\0') {
        if (path[2] == '/') {
            return false; /* "sd/" is not the root form; use "sd" */
        }
        if (!allow_root) {
            return false; /* a file path cannot be the card root */
        }
    } else if (!mos_path_valid_rel(rest)) {
        return false;
    }
    const char* root = mos_rt_sd_root();
    if (root == NULL || root[0] == '\0' || !mos_path_join(out, cap, root, rest)) {
        return false;
    }
    size_t root_len = strlen(root);
    if (strncmp(out, root, root_len) != 0 ||
        (out[root_len] != '\0' && out[root_len] != '/')) {
        return false;
    }
    return true;
}

bool mos_sd_access(uint32_t permissions) {
    return (permissions & MOS_PERM_SD_READ) != 0;
}
