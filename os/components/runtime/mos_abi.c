/* The struct mos_api an app receives, plus the runtime-owned symbol table.
 *
 * Groups implemented here: storage, system, tasks, net (stub), audio. The ui/
 * text/canvas groups come from the shell through mos_abi_set_ui_group().
 * Every callback is safe to call from app tasks; the only shared state is the
 * current app id (fixed while the app runs) and the handle pools.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "mos_hal.h"
#include "mos_http.h"
#include "mos_intents.h"
#include "mos_reading_context.h"
#include "mos_redact.h"
#include "mos_rt.h"
#include "mos_secrets.h"
#include "mos_services.h"
#include "mos_storage_replace.h"
#include "mos_time_snapshot.h"

/* The service enum uses the chip's own mode numbers (MOS_AUDIO_CHIP_ROUTE_*,
 * 1/2/3); the app sees the ABI's 0/1 (MOS_AUDIO_ROUTE_*). They are separate
 * names precisely so both headers can be included together. */
#include "mos_audio.h"
#include "mos_audio_microphone.h"
#include "mos_audio_session.h"

#define ABI_MAX_FILES 32
#define ABI_MAX_MUTEXES 16
#define ABI_MAX_TASKS 8
#define ABI_PATH_MAX 256

typedef struct {
    FILE* file;
    uint32_t flags;
    bool user_area; /* opened through the "user/" prefix: re-check at write time */
    bool sd_area;   /* opened through the "sd/" prefix: always read-only */
} abi_file_t;

typedef struct {
    void (*fn)(void*);
    void* arg;
    SemaphoreHandle_t done;
    volatile bool finished;
    bool used;
} abi_task_t;

static struct mos_api s_api;
static char s_app_id[48];
static bool s_ui_installed;
static uint32_t s_permissions;
static uint64_t s_base_caps;
/* Last path a bound app passed to audio_play(), for mos_audio_info_t.track.
 * Bounded copy: the app's string is only valid for the call itself. */
static char s_audio_track[ABI_PATH_MAX];

static void recompute_caps(void) {
    uint64_t caps = s_base_caps;
    /* The local-time snapshot is a core host service available to every app. */
    caps |= MOS_CAP_LOCAL_TIME | MOS_CAP_FILE_EXCLUSIVE;
    if ((s_permissions & MOS_PERM_NET) != 0) {
        caps |= MOS_CAP_NET | MOS_CAP_WEB_FETCH;
    }
    if ((s_permissions & MOS_PERM_SECRETS) != 0) {
        caps |= MOS_CAP_SECRETS;
    }
    if ((s_permissions & MOS_PERM_AUDIO) != 0) {
        caps |= MOS_CAP_AUDIO;
        caps |= MOS_CAP_AUDIO_SESSION;
        if (mos_audio_session_queue_ready()) {
            caps |= MOS_CAP_AUDIO_QUEUE;
        }
    }
    if ((s_permissions & MOS_PERM_MICROPHONE) != 0 && mos_audio_capture_ready()) {
        caps |= MOS_CAP_MICROPHONE;
    }
    if (mos_reading_context_ready() && mos_user_access(s_permissions, false)) {
        caps |= MOS_CAP_READING_CONTEXT;
    }
    if (mos_intents_ready()) {
        caps |= MOS_CAP_INTENTS | MOS_CAP_INTENT_NOTE_HANDOFF;
    }
    if (s_ui_installed) {
        caps |= MOS_CAP_UI | MOS_CAP_CANVAS | MOS_CAP_FONTS | MOS_CAP_TOUCH |
                MOS_CAP_KEYBOARD | MOS_CAP_DIALOGS;
    }
    s_api.caps = caps;
}

static abi_file_t* s_files[ABI_MAX_FILES];
static SemaphoreHandle_t s_file_lock;
static SemaphoreHandle_t s_mutex_pool[ABI_MAX_MUTEXES];
static abi_task_t s_tasks[ABI_MAX_TASKS];
static SemaphoreHandle_t s_task_lock;

/* Weak hook: the shell may implement this to return home when an app calls
 * api->exit(). Without it, api->exit() only sets the exit flag. */
extern void mos_shell_app_exit(void) __attribute__((weak));

/* ------------------------------------------------------------- helpers */

static bool app_path(char* out, size_t cap, const char* rel) {
    if (s_app_id[0] == '\0') {
        return false;
    }
    char data[ABI_PATH_MAX];
    mos_app_data_path(data, sizeof(data), s_app_id);
    if (data[0] == '\0') {
        return false;
    }
    if (rel == NULL || rel[0] == '\0') {
        snprintf(out, cap, "%s", data);
        return true;
    }
    if (!mos_path_valid_rel(rel)) {
        return false;
    }
    return mos_path_join(out, cap, data, rel);
}

typedef enum {
    PATH_OK = 0,
    PATH_INVALID = -1,
    PATH_DENIED = -2,
} path_result_t;

/* Resolve an app-supplied path. Paths beginning "user/" (or the bare "user")
 * select the shared user area and are gated by the manifest permissions;
 * everything else keeps the old app-relative meaning. `write` is true for any
 * operation that can modify what it names. */
static path_result_t target_path(char* out, size_t cap, const char* path, const char* op,
                                 bool write, bool allow_root) {
    if (mos_path_sd_prefix(path, NULL)) {
        if (write || !mos_sd_access(s_permissions)) {
            RT_LOGE("operation=%s stage=permission result=denied", op);
            return PATH_DENIED;
        }
        if (!mos_path_sd_resolve(out, cap, path, allow_root) ||
            !mos_path_contained_host(mos_rt_sd_root(), out)) {
            RT_LOGE("operation=%s stage=path result=invalid", op);
            return PATH_INVALID;
        }
        return PATH_OK;
    }
    if (mos_path_user_prefix(path, NULL)) {
        if (!mos_user_access(s_permissions, write)) {
            RT_LOGE("operation=%s stage=permission result=denied", op);
            return PATH_DENIED;
        }
        char root[ABI_PATH_MAX];
        mos_user_root_path(root, sizeof(root));
        if (!mos_path_user_resolve(out, cap, path, allow_root) || root[0] == '\0' ||
            !mos_path_contained_host(root, out)) {
            RT_LOGE("operation=%s stage=path result=invalid", op);
            return PATH_INVALID;
        }
        return PATH_OK;
    }
    if (!app_path(out, cap, path)) {
        RT_LOGE("operation=%s stage=path result=invalid", op);
        return PATH_INVALID;
    }
    char root[ABI_PATH_MAX];
    mos_app_data_path(root, sizeof(root), s_app_id);
    if (root[0] == '\0' || !mos_path_contained_host(root, out)) {
        RT_LOGE("operation=%s stage=path result=invalid", op);
        return PATH_INVALID;
    }
    return PATH_OK;
}

static int32_t path_error(path_result_t result) {
    return result == PATH_DENIED ? MOS_ERR_DENIED : MOS_ERR_INVALID;
}

static bool make_parent(const char* path) {
    char buffer[ABI_PATH_MAX];
    snprintf(buffer, sizeof(buffer), "%s", path);
    char* slash = strrchr(buffer, '/');
    if (slash == NULL) {
        return true;
    }
    *slash = '\0';
    return buffer[0] != '\0' ? mos_mkdir_p(buffer) : true;
}

static void track_file(abi_file_t* handle) {
    if (s_file_lock != NULL) {
        xSemaphoreTake(s_file_lock, portMAX_DELAY);
    }
    for (int i = 0; i < ABI_MAX_FILES; ++i) {
        if (s_files[i] == NULL) {
            s_files[i] = handle;
            break;
        }
    }
    if (s_file_lock != NULL) {
        xSemaphoreGive(s_file_lock);
    }
}

static void untrack_file(abi_file_t* handle) {
    if (s_file_lock != NULL) {
        xSemaphoreTake(s_file_lock, portMAX_DELAY);
    }
    for (int i = 0; i < ABI_MAX_FILES; ++i) {
        if (s_files[i] == handle) {
            s_files[i] = NULL;
            break;
        }
    }
    if (s_file_lock != NULL) {
        xSemaphoreGive(s_file_lock);
    }
}

/* ------------------------------------------------------------- storage */

static void* abi_file_open(void* host, const char* path, uint32_t flags) {
    (void)host;
    bool read = (flags & MOS_FILE_READ) != 0;
    bool write = (flags & MOS_FILE_WRITE) != 0;
    bool create = (flags & MOS_FILE_CREATE) != 0;
    bool truncate = (flags & MOS_FILE_TRUNCATE) != 0;
    bool append = (flags & MOS_FILE_APPEND) != 0;
    bool exclusive = (flags & MOS_FILE_EXCLUSIVE) != 0;
    if (exclusive && flags != (MOS_FILE_WRITE | MOS_FILE_CREATE | MOS_FILE_EXCLUSIVE)) return NULL;
    if (!read && !write && !create && !append) {
        RT_LOGE("operation=file_open stage=flags result=invalid");
        return NULL;
    }
    char full[ABI_PATH_MAX];
    if (target_path(full, sizeof(full), path, "file_open",
                    write || create || truncate || append, false) != PATH_OK) {
        return NULL;
    }
    if (mos_storage_replace_prepare_path(full) != 0) {
        RT_LOGE("operation=file_open stage=recovery result=failed");
        return NULL;
    }
    if (mos_storage_replace_artifact_protected(full)) {
        RT_LOGE("operation=file_open stage=artifact result=protected");
        return NULL;
    }
    if (create) {
        make_parent(full);
    }
    const char* mode;
    if (append) {
        mode = "ab";
    } else if (read && !write) {
        mode = "rb";
    } else if (create) {
        mode = "w+b";
    } else {
        mode = "r+b";
    }
    FILE* file;
    if (exclusive) {
        /* FatFS maps O_CREAT | O_EXCL to FA_CREATE_NEW. Never retry as w+b. */
        int fd = open(full, O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (fd < 0) return NULL;
        file = fdopen(fd, "wb");
        if (!file) close(fd);
    } else {
        file = fopen(full, mode);
        if (file == NULL && create && !truncate) file = fopen(full, "w+b");
    }
    if (file == NULL) {
        RT_LOGE("operation=file_open stage=fopen result=failed");
        return NULL;
    }
    if (truncate && !create) {
        if (ftruncate(fileno(file), 0) != 0) {
            fclose(file);
            RT_LOGE("operation=file_open stage=truncate result=failed");
            return NULL;
        }
        fseek(file, 0, SEEK_SET);
    }
    abi_file_t* handle = (abi_file_t*)mos_rt_alloc(sizeof(*handle));
    if (handle == NULL) {
        fclose(file);
        RT_LOGE("operation=file_open stage=alloc result=no_memory");
        return NULL;
    }
    handle->file = file;
    handle->flags = flags;
    handle->user_area = mos_path_user_prefix(path, NULL);
    handle->sd_area = mos_path_sd_prefix(path, NULL);
    track_file(handle);
    return handle;
}

static int32_t abi_file_read(void* host, void* file, void* buffer, uint32_t bytes) {
    (void)host;
    if (file == NULL || buffer == NULL) {
        return MOS_ERR_INVALID;
    }
    abi_file_t* handle = (abi_file_t*)file;
    if ((handle->user_area && !mos_user_access(s_permissions, false)) ||
        (handle->sd_area && !mos_sd_access(s_permissions))) {
        RT_LOGE("operation=file_read stage=permission result=denied");
        return MOS_ERR_DENIED;
    }
    size_t got = fread(buffer, 1, bytes, handle->file);
    if (got == 0 && ferror(((abi_file_t*)file)->file)) {
        RT_LOGE("operation=file_read result=io");
        return MOS_ERR_IO;
    }
    return (int32_t)got;
}

static int32_t abi_file_write(void* host, void* file, const void* buffer,
                              uint32_t bytes) {
    (void)host;
    if (file == NULL || (buffer == NULL && bytes > 0)) {
        return MOS_ERR_INVALID;
    }
    abi_file_t* handle = (abi_file_t*)file;
    /* A handle opened by a user-read-only app must refuse writes even if it
     * somehow got a writable FILE*. */
    if ((handle->user_area && !mos_user_access(s_permissions, true)) || handle->sd_area) {
        RT_LOGE("operation=file_write stage=permission result=denied");
        return MOS_ERR_DENIED;
    }
    size_t put = fwrite(buffer, 1, bytes, handle->file);
    if (put != bytes) {
        RT_LOGE("operation=file_write result=io");
        return MOS_ERR_IO;
    }
    return (int32_t)put;
}

static int32_t abi_file_seek(void* host, void* file, int64_t offset, int whence) {
    (void)host;
    if (file == NULL) {
        return MOS_ERR_INVALID;
    }
    if (offset < INT32_MIN || offset > INT32_MAX) {
        return MOS_ERR_INVALID;
    }
    if (fseek(((abi_file_t*)file)->file, (long)offset, whence) != 0) {
        return MOS_ERR_IO;
    }
    long position = ftell(((abi_file_t*)file)->file);
    return position < 0 ? MOS_ERR_IO : (int32_t)position;
}

static int64_t abi_file_size(void* host, void* file) {
    (void)host;
    if (file == NULL) {
        return MOS_ERR_INVALID;
    }
    FILE* f = ((abi_file_t*)file)->file;
    long position = ftell(f);
    if (position < 0 || fseek(f, 0, SEEK_END) != 0) {
        return MOS_ERR_IO;
    }
    long size = ftell(f);
    fseek(f, position, SEEK_SET);
    return size;
}

static void abi_file_close(void* host, void* file) {
    (void)host;
    if (file == NULL) {
        return;
    }
    abi_file_t* handle = (abi_file_t*)file;
    untrack_file(handle);
    fclose(handle->file);
    mos_rt_free(handle);
}

static int32_t abi_file_truncate(void* host, const char* path, int64_t size) {
    (void)host;
    if (size < 0) {
        return MOS_ERR_INVALID;
    }
    char full[ABI_PATH_MAX];
    path_result_t resolved =
        target_path(full, sizeof(full), path, "file_truncate", true, false);
    if (resolved != PATH_OK) {
        return path_error(resolved);
    }
    if (mos_storage_replace_prepare_path(full) != 0) {
        return MOS_ERR_IO;
    }
    if (mos_storage_replace_artifact_protected(full)) {
        return MOS_ERR_BUSY;
    }
    FILE* file = fopen(full, "r+b");
    if (file == NULL) {
        return MOS_ERR_IO;
    }
    int rc = ftruncate(fileno(file), (off_t)size);
    fclose(file);
    return rc == 0 ? MOS_OK : MOS_ERR_IO;
}

static int32_t abi_file_remove(void* host, const char* path) {
    (void)host;
    char full[ABI_PATH_MAX];
    path_result_t resolved = target_path(full, sizeof(full), path, "file_remove", true, false);
    if (resolved != PATH_OK) {
        return path_error(resolved);
    }
    if (mos_storage_replace_prepare_path(full) != 0) {
        return MOS_ERR_IO;
    }
    if (mos_storage_replace_artifact_protected(full)) {
        return MOS_ERR_BUSY;
    }
    return unlink(full) == 0 ? MOS_OK : MOS_ERR_IO;
}

static int32_t abi_file_rename(void* host, const char* from, const char* to) {
    (void)host;
    char source[ABI_PATH_MAX];
    char destination[ABI_PATH_MAX];
    /* Moving out of the user area destroys the source; moving into it creates
     * the destination, so both ends are write-checked. */
    path_result_t resolved =
        target_path(source, sizeof(source), from, "file_rename", true, false);
    if (resolved != PATH_OK) {
        return path_error(resolved);
    }
    resolved = target_path(destination, sizeof(destination), to, "file_rename", true, false);
    if (resolved != PATH_OK) {
        return path_error(resolved);
    }
    if (mos_storage_replace_prepare_path(destination) != 0 ||
        mos_storage_replace_prepare_path(source) != 0) {
        return MOS_ERR_IO;
    }
    if (mos_storage_replace_artifact_protected(source) ||
        mos_storage_replace_artifact_protected(destination)) {
        RT_LOGE("operation=file_rename stage=artifact result=protected");
        return MOS_ERR_BUSY;
    }
    if (make_parent(destination)) {
        /* best effort */
    }
    return mos_storage_replace_file(source, destination);
}

static int32_t abi_dir_list(void* host, const char* path, void* out,
                            uint32_t max_bytes) {
    (void)host;
    char full[ABI_PATH_MAX];
    /* NULL/"" lists the app data root; "user" lists the shared user area
     * (needs user-read). Both use the same JSON shape. */
    path_result_t resolved = target_path(full, sizeof(full), path, "dir_list", false, true);
    if (resolved != PATH_OK) {
        return path_error(resolved);
    }
    if (mos_storage_replace_prepare_path(full) != 0) {
        return MOS_ERR_IO;
    }
    char* buffer = (char*)out;
    if (buffer == NULL || max_bytes < 4) {
        return MOS_ERR_INVALID;
    }
    DIR* dir = opendir(full);
    if (dir == NULL) {
        return MOS_ERR_IO;
    }
    uint32_t used = 0;
    int written = snprintf(buffer, max_bytes, "[");
    if (written < 0) {
        closedir(dir);
        return MOS_ERR_IO;
    }
    used = (uint32_t)written;
    struct dirent* entry = NULL;
    bool first = true;
    for (;;) {
        errno = 0;
        entry = readdir(dir);
        if (!entry) {
            if (!errno) break;
            closedir(dir);
            return MOS_ERR_IO;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (strpbrk(entry->d_name, "\"\\") != NULL) {
            continue; /* not representable in the JSON listing */
        }
        char child[ABI_PATH_MAX];
        if (!mos_path_join(child, sizeof(child), full, entry->d_name)) {
            continue;
        }
        if (strncmp(entry->d_name, ".mosrep.", 8) == 0 &&
            mos_storage_replace_artifact_hidden(child)) {
            continue;
        }
        struct stat st;
        if (stat(child, &st) != 0) {
            /* A partial listing cannot prove a file absent to a caller. */
            closedir(dir);
            return MOS_ERR_IO;
        }
        uint32_t size = S_ISDIR(st.st_mode) ? 0 : (uint32_t)st.st_size;
        int n = snprintf(buffer + used, max_bytes - used, "%s{\"name\":\"%s\",\"type\":\"%s\",\"size\":%u}",
                         first ? "" : ",", entry->d_name,
                         S_ISDIR(st.st_mode) ? "dir" : "file", (unsigned)size);
        if (n < 0 || (uint32_t)n >= max_bytes - used) {
            closedir(dir);
            buffer[max_bytes - 1] = '\0';
            return MOS_ERR_NOMEM;
        }
        used += (uint32_t)n;
        first = false;
    }
    closedir(dir);
    if (used + 2 > max_bytes) {
        return MOS_ERR_NOMEM;
    }
    buffer[used++] = ']';
    buffer[used] = '\0';
    return (int32_t)used;
}

static int32_t abi_shared_read_at(void* host, const char* path, int64_t offset,
                                  void* buffer, uint32_t bytes, uint32_t* read);

static int32_t abi_shared_read(void* host, const char* path, void* buffer,
                               uint32_t bytes, uint32_t* read) {
    return abi_shared_read_at(host, path, 0, buffer, bytes, read);
}

static int32_t abi_shared_read_at(void* host, const char* path, int64_t offset,
                                  void* buffer, uint32_t bytes, uint32_t* read) {
    (void)host;
    if (read != NULL) {
        *read = 0;
    }
    if (buffer == NULL || offset < 0 || !mos_path_valid_rel(path)) {
        return MOS_ERR_INVALID;
    }
    if (offset > 0x7FFFFFFF) { /* long is 32-bit on the device */
        return MOS_ERR_INVALID;
    }
    char root[ABI_PATH_MAX];
    mos_shared_root_path(root, sizeof(root));
    char full[ABI_PATH_MAX];
    if (!mos_path_join(full, sizeof(full), root, path)) {
        return MOS_ERR_INVALID;
    }
    FILE* file = fopen(full, "rb");
    if (file == NULL) {
        return MOS_ERR_IO;
    }
    if (offset > 0 && fseek(file, (long)offset, SEEK_SET) != 0) {
        fclose(file);
        return MOS_ERR_IO;
    }
    size_t got = fread(buffer, 1, bytes, file);
    fclose(file);
    if (read != NULL) {
        *read = (uint32_t)got;
    }
    return MOS_OK;
}

static int32_t abi_dir_create(void* host, const char* path) {
    (void)host;
    char full[ABI_PATH_MAX];
    path_result_t resolved =
        target_path(full, sizeof(full), path, "dir_create", true, true);
    if (resolved != PATH_OK) {
        return path_error(resolved);
    }
    if (mos_storage_replace_prepare_path(full) != 0) {
        return MOS_ERR_IO;
    }
    if (!mos_mkdir_p(full)) {
        RT_LOGE("operation=dir_create stage=mkdir result=io");
        return MOS_ERR_IO;
    }
    return MOS_OK;
}

/* -------------------------------------------------------------- system */

static int64_t abi_time_epoch(void* host) {
    (void)host;
    return mos_svc_time();
}

static int32_t abi_battery_percent(void* host) {
    (void)host;
    return mos_hal_battery_percent();
}

static void abi_notify(void* host, const char* title, const char* text) {
    (void)host;
    (void)title;
    mos_svc_toast(text);
}

static void abi_vibrate(void* host, uint32_t ms) {
    (void)host;
    (void)ms;
}

static void abi_keep_awake(void* host, bool on) {
    (void)host;
    mos_svc_keep_awake(on);
}

static void abi_exit(void* host, int32_t code) {
    (void)host;
    (void)code;
    RT_LOGI("operation=exit result=requested");
    /* Latch the request first: the shell polls mos_runtime_exit_requested()
     * and/or implements the weak hook. */
    extern void mos_runtime_latch_exit(void);
    mos_runtime_latch_exit();
    if (mos_shell_app_exit != NULL) {
        mos_shell_app_exit();
    }
}

static bool abi_setting_get(void* host, const char* key, char* out,
                            uint32_t max_bytes) {
    (void)host;
    return mos_svc_settings_get(key, out, max_bytes);
}

static bool abi_setting_set(void* host, const char* key, const char* value) {
    (void)host;
    return mos_svc_settings_set(key, value);
}

/* --------------------------------------------------------------- tasks */

static void task_trampoline(void* arg) {
    abi_task_t* task = (abi_task_t*)arg;
    task->fn(task->arg);
    xSemaphoreTake(s_task_lock, portMAX_DELAY);
    if (task->done != NULL) {
        xSemaphoreGive(task->done);
    }
    task->finished = true;
    xSemaphoreGive(s_task_lock);
    vTaskDelete(NULL);
}

static void* abi_task_spawn(void* host, void (*fn)(void*), void* arg,
                            const char* name, uint32_t stack_bytes,
                            int32_t priority) {
    (void)host;
    if (fn == NULL || s_task_lock == NULL) {
        return NULL;
    }
    if (stack_bytes < 4096) {
        stack_bytes = 4096;
    }
    if (stack_bytes > 64 * 1024) {
        stack_bytes = 64 * 1024;
    }
    if (priority < 1) {
        priority = 1;
    }
    if (priority > configMAX_PRIORITIES - 1) {
        priority = configMAX_PRIORITIES - 1;
    }
    if (s_task_lock != NULL) {
        xSemaphoreTake(s_task_lock, portMAX_DELAY);
    }
    abi_task_t* slot = NULL;
    for (int i = 0; i < ABI_MAX_TASKS; ++i) {
        if (!s_tasks[i].used) {
            slot = &s_tasks[i];
            break;
        }
    }
    if (slot == NULL) {
        if (s_task_lock != NULL) {
            xSemaphoreGive(s_task_lock);
        }
        RT_LOGE("operation=task_spawn stage=slot result=full");
        return NULL;
    }
    slot->used = true;
    slot->fn = fn;
    slot->arg = arg;
    slot->finished = false;
    slot->done = xSemaphoreCreateBinary();
    if (slot->done == NULL) {
        slot->used = false;
        if (s_task_lock != NULL) {
            xSemaphoreGive(s_task_lock);
        }
        RT_LOGE("operation=task_spawn stage=semaphore result=no_memory");
        return NULL;
    }
    TaskHandle_t handle = NULL;
    BaseType_t rc = xTaskCreate(task_trampoline, name != NULL ? name : "app_task",
                                (configSTACK_DEPTH_TYPE)stack_bytes, /* ESP-IDF uses bytes */
                                slot, (UBaseType_t)priority, &handle);
    if (rc != pdPASS) {
        vSemaphoreDelete(slot->done);
        slot->done = NULL;
        slot->used = false;
        if (s_task_lock != NULL) {
            xSemaphoreGive(s_task_lock);
        }
        RT_LOGE("operation=task_spawn stage=create result=no_memory");
        return NULL;
    }
    if (s_task_lock != NULL) {
        xSemaphoreGive(s_task_lock);
    }
    return slot;
}

static void abi_task_join(void* host, void* task_ptr) {
    (void)host;
    if (task_ptr == NULL) {
        return;
    }
    abi_task_t* task = (abi_task_t*)task_ptr;
    if (!task->used) {
        return;
    }
    if (task->done != NULL) {
        if (xSemaphoreTake(task->done, pdMS_TO_TICKS(30000)) != pdTRUE) {
            RT_LOGE("operation=task_join result=timeout");
            return;
        }
    }
    xSemaphoreTake(s_task_lock, portMAX_DELAY);
    if (task->done) vSemaphoreDelete(task->done);
    task->done = NULL;
    task->used = false;
    task->finished = true;
    if (s_task_lock != NULL) {
        xSemaphoreGive(s_task_lock);
    }
}

static void* abi_mutex_create(void* host) {
    (void)host;
    for (int i = 0; i < ABI_MAX_MUTEXES; ++i) {
        if (s_mutex_pool[i] == NULL) {
            SemaphoreHandle_t mutex = xSemaphoreCreateRecursiveMutex();
            if (mutex == NULL) {
                RT_LOGE("operation=mutex_create result=no_memory");
                return NULL;
            }
            s_mutex_pool[i] = mutex;
            return mutex;
        }
    }
    RT_LOGE("operation=mutex_create result=full");
    return NULL;
}

static bool abi_mutex_lock(void* host, void* mutex, uint32_t timeout_ms) {
    (void)host;
    if (mutex == NULL) {
        return false;
    }
    TickType_t ticks = timeout_ms == 0 ? 0 : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive((SemaphoreHandle_t)mutex, ticks) == pdTRUE;
}

static void abi_mutex_unlock(void* host, void* mutex) {
    (void)host;
    if (mutex != NULL) {
        xSemaphoreGiveRecursive((SemaphoreHandle_t)mutex);
    }
}

static void abi_sleep_ms(void* host, uint32_t ms) {
    (void)host;
    vTaskDelay(pdMS_TO_TICKS(ms > 0 ? ms : 1));
}

/* ----------------------------------------------------------------- net */
uint32_t mos_abi_permissions(void) {
    return s_permissions;
}

/* Legacy ABI-2 field: headers + streaming only; the status is not returned. */
static int32_t abi_http_request(void* host, const char* method, const char* url,
                                const char* headers, const uint8_t* body,
                                uint32_t body_len,
                                void (*on_chunk)(void* ctx, const uint8_t* data,
                                                 uint32_t len),
                                void* ctx) {
    (void)host;
    if ((s_permissions & MOS_PERM_NET) == 0) {
        RT_LOGE("operation=http stage=permission result=denied");
        return MOS_ERR_DENIED;
    }
    int32_t status = 0;
    int32_t rc = mos_http_execute(method, url, headers, body, body_len, 30000, &status,
                                  on_chunk, ctx);
    if (rc != MOS_OK) {
        return rc;
    }
    if (status < 200 || status >= 300) {
        char redacted[512];
        mos_redact_url(url, redacted, sizeof(redacted));
        RT_LOGE("operation=http stage=status status=%d url=%s", (int)status, redacted);
        return MOS_ERR_IO;
    }
    return MOS_OK;
}

/* ABI 2.1: headers, timeout, status and the same streaming callback. */
static int32_t abi_http_request_ex(void* host, const char* method, const char* url,
                                   const char* headers, const uint8_t* body,
                                   uint32_t body_len, uint32_t timeout_ms,
                                   int32_t* status_out,
                                   void (*on_chunk)(void* ctx, const uint8_t* data,
                                                    uint32_t len),
                                   void* ctx) {
    (void)host;
    if ((s_permissions & MOS_PERM_NET) == 0) {
        RT_LOGE("operation=http stage=permission result=denied");
        return MOS_ERR_DENIED;
    }
    return mos_http_execute(method, url, headers, body, body_len, timeout_ms, status_out,
                            on_chunk, ctx);
}

/* ------------------------------------------------------- browser fetch */

/* One app fetch at a time: the net layer's cookie jar and cancel token are
 * single-session. Guarded by s_task_lock. */
static bool s_web_busy;
static bool s_web_used; /* the bound app fetched: clear its cookies on release */
/* App whose cookies the jar holds. A fetch by any other app clears it first,
 * so cookies never cross apps even when a release could not clear them. */
static char s_web_owner[sizeof(s_app_id)];

static bool web_allowed(const char* operation) {
    if ((s_permissions & MOS_PERM_NET) == 0 || (s_api.caps & MOS_CAP_WEB_FETCH) == 0) {
        RT_LOGE("operation=%s stage=permission result=denied", operation);
        return false;
    }
    return true;
}

static int32_t abi_web_fetch(void* host, const char* url, uint32_t timeout_ms, uint32_t flags,
                             bool (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len),
                             void* ctx, mos_web_fetch_result_t* out, uint32_t out_size) {
    (void)host;
    if (!web_allowed("web_fetch")) {
        return MOS_ERR_DENIED;
    }
    if (url == NULL || out == NULL || out_size != sizeof(*out) ||
        out->struct_size != sizeof(*out)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_WEB_FETCH_VERSION || flags != 0) {
        return MOS_ERR_UNSUPPORTED;
    }
    xSemaphoreTake(s_task_lock, portMAX_DELAY);
    const bool busy = s_web_busy;
    if (!busy) {
        s_web_busy = true;
        s_web_used = true;
    }
    xSemaphoreGive(s_task_lock);
    if (busy) {
        return MOS_ERR_BUSY;
    }
    if (strcmp(s_web_owner, s_app_id) != 0) {
        mos_http_web_clear_session();
        memcpy(s_web_owner, s_app_id, sizeof(s_web_owner));
    }
    const uint32_t size = out->struct_size, version = out->version;
    memset(out, 0, sizeof(*out));
    out->struct_size = size;
    out->version = version;
    int32_t rc = mos_http_web_fetch(url, timeout_ms, on_chunk, ctx, out);
    xSemaphoreTake(s_task_lock, portMAX_DELAY);
    s_web_busy = false;
    xSemaphoreGive(s_task_lock);
    return rc;
}

static void abi_web_fetch_cancel(void* host) {
    (void)host;
    if ((s_permissions & MOS_PERM_NET) != 0) {
        mos_http_web_cancel();
    }
}

static int32_t abi_web_resolve_link(void* host, const char* base_url, const char* link,
                                    char* out, uint32_t cap) {
    (void)host;
    if (!web_allowed("web_resolve_link")) {
        return MOS_ERR_DENIED;
    }
    if (base_url == NULL || link == NULL || out == NULL || cap == 0) {
        return MOS_ERR_INVALID;
    }
    return mos_http_web_resolve_link(base_url, link, out, cap);
}

/* The jar must not change under a running fetch, so this only clears when idle. */
static bool web_clear_if_idle(void) {
    xSemaphoreTake(s_task_lock, portMAX_DELAY);
    const bool idle = !s_web_busy;
    xSemaphoreGive(s_task_lock);
    if (idle) {
        mos_http_web_clear_session();
    }
    return idle;
}

static void abi_web_clear_session(void* host) {
    (void)host;
    if ((s_permissions & MOS_PERM_NET) != 0) {
        (void)web_clear_if_idle();
    }
}

/* ------------------------------------------------------------- secrets */

static bool secrets_allowed(void) {
    if ((s_permissions & MOS_PERM_SECRETS) == 0) {
        RT_LOGE("operation=secret stage=permission result=denied");
        return false;
    }
    if (s_app_id[0] == '\0') {
        return false;
    }
    return true;
}

bool mos_abi_secret_set(void* host, const char* key, const char* value) {
    (void)host;
    return secrets_allowed() && mos_secrets_set(s_app_id, key, value);
}

bool mos_abi_secret_get(void* host, const char* key, char* out, uint32_t max_bytes) {
    (void)host;
    return secrets_allowed() && mos_secrets_get(s_app_id, key, out, max_bytes);
}

bool mos_abi_secret_remove(void* host, const char* key) {
    (void)host;
    return secrets_allowed() && mos_secrets_remove(s_app_id, key);
}

/* --------------------------------------------------------------- audio */

/* Manifest permission and the advertised capability are both required: an app
 * that checked MOS_CAP_AUDIO and one that did not get the same answer. */
static bool audio_allowed(void) {
    if ((s_permissions & MOS_PERM_AUDIO) == 0 ||
        (s_api.caps & MOS_CAP_AUDIO) == 0) {
        RT_LOGE("operation=audio stage=permission result=denied");
        return false;
    }
    return true;
}

/* Service result -> ABI result. There is no NOTFOUND code, so a missing
 * SD/file (ENOENT) and read/decode/I2S failures (EIO) are both MOS_ERR_IO; a
 * service that is not up (ENOTREADY) or cannot do the request is UNSUPPORTED
 * so the app can degrade. */
static int32_t audio_error(int rc, const char* stage) {
    RT_LOGE("operation=audio stage=%s result=error rc=%d", stage, rc);
    switch (rc) {
        case MOS_AUDIO_OK:
            return MOS_OK;
        case MOS_AUDIO_EBUSY:
            return MOS_ERR_BUSY;
        case MOS_AUDIO_EINVAL:
            return MOS_ERR_INVALID;
        case MOS_AUDIO_ENOTREADY:
        case MOS_AUDIO_EUNSUPPORTED:
            return MOS_ERR_UNSUPPORTED;
        case MOS_AUDIO_ENOENT:
        case MOS_AUDIO_EIO:
        default:
            return MOS_ERR_IO;
    }
}

/* ABI route (0 local, 1 BT) -> the chip mode the service takes (1, 2). */
static int audio_route_to_chip(uint32_t route) {
    switch (route) {
        case MOS_AUDIO_ROUTE_LOCAL:
            return MOS_AUDIO_CHIP_ROUTE_LOCAL;
        case MOS_AUDIO_ROUTE_BT:
            return MOS_AUDIO_CHIP_ROUTE_BT;
        default:
            return 0;
    }
}

/* Chip mode -> ABI route. BT receive (phone -> chip) still reaches the app
 * over Bluetooth, so it reports BT. */
static uint32_t audio_route_from_chip(int route) {
    if (route == (int)MOS_AUDIO_CHIP_ROUTE_BT ||
        route == (int)MOS_AUDIO_CHIP_ROUTE_BT_RECEIVE) {
        return MOS_AUDIO_ROUTE_BT;
    }
    return MOS_AUDIO_ROUTE_LOCAL;
}

/* audio_play() uses the path rules apps already know: app-relative,
 * "user/..." (needs user-read) and "shared/..." (read-only, no extra
 * permission, exactly like shared_read). */
static path_result_t audio_path(char* out, size_t cap, const char* path) {
    if (strncmp(path, "shared", 6) == 0 && (path[6] == '\0' || path[6] == '/')) {
        const char* rest = path + 6;
        if (*rest == '/') {
            ++rest;
        }
        char root[ABI_PATH_MAX];
        mos_shared_root_path(root, sizeof(root));
        if (*rest == '\0' || root[0] == '\0' || !mos_path_valid_rel(rest) ||
            !mos_path_join(out, cap, root, rest)) {
            RT_LOGE("operation=audio stage=path result=invalid");
            return PATH_INVALID;
        }
        return PATH_OK;
    }
    return target_path(out, cap, path, "audio", false, false);
}

static int32_t abi_audio_play(void* host, const char* path, uint32_t flags) {
    (void)host;
    if (!audio_allowed()) {
        return MOS_ERR_DENIED;
    }
    if (path == NULL || path[0] == '\0' ||
        (flags & ~(uint32_t)MOS_AUDIO_LOOP) != 0) {
        RT_LOGE("operation=audio stage=args result=invalid");
        return MOS_ERR_INVALID;
    }
    char full[ABI_PATH_MAX];
    path_result_t resolved = audio_path(full, sizeof(full), path);
    if (resolved != PATH_OK) {
        return path_error(resolved);
    }
    int rc = mos_audio_play_file(full);
    if (rc != MOS_AUDIO_OK) {
        return audio_error(rc, "play");
    }
    snprintf(s_audio_track, sizeof(s_audio_track), "%s", path);
    /* Loop belongs to this play, not to whoever played last: apply it on every
     * call so a previous loop does not leak into this app. */
    rc = mos_audio_set_loop((flags & MOS_AUDIO_LOOP) != 0, 0);
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "loop");
}

static int32_t abi_audio_pause(void* host) {
    (void)host;
    if (!audio_allowed()) {
        return MOS_ERR_DENIED;
    }
    int rc = mos_audio_pause();
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "pause");
}

static int32_t abi_audio_resume(void* host) {
    (void)host;
    if (!audio_allowed()) {
        return MOS_ERR_DENIED;
    }
    int rc = mos_audio_resume();
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "resume");
}

static int32_t abi_audio_stop(void* host) {
    (void)host;
    if (!audio_allowed()) {
        return MOS_ERR_DENIED;
    }
    int rc = mos_audio_stop();
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "stop");
}

static int32_t abi_audio_seek_ms(void* host, uint32_t position_ms) {
    (void)host;
    if (!audio_allowed()) {
        return MOS_ERR_DENIED;
    }
    int rc = mos_audio_seek(position_ms);
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "seek");
}

static int32_t abi_audio_volume(void* host, int32_t percent) {
    (void)host;
    if (!audio_allowed()) {
        return MOS_ERR_DENIED;
    }
    if (percent < 0 || percent > 100) {
        RT_LOGE("operation=audio stage=volume result=invalid");
        return MOS_ERR_INVALID;
    }
    int rc = mos_audio_volume(percent);
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "volume");
}

static int32_t abi_audio_route(void* host, uint32_t route) {
    (void)host;
    if (!audio_allowed()) {
        return MOS_ERR_DENIED;
    }
    int chip = audio_route_to_chip(route);
    if (chip == 0) {
        RT_LOGE("operation=audio stage=route result=invalid");
        return MOS_ERR_INVALID;
    }
    int rc = mos_audio_route((mos_audio_chip_route_t)chip);
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "route");
}

static int32_t abi_audio_info(void* host, mos_audio_info_t* out) {
    (void)host;
    if (!audio_allowed()) {
        return MOS_ERR_DENIED;
    }
    if (out == NULL) {
        return MOS_ERR_INVALID;
    }
    mos_audio_status_t status;
    int rc = mos_audio_status(&status);
    if (rc != MOS_AUDIO_OK) {
        return audio_error(rc, "status");
    }
    memset(out, 0, sizeof(*out));
    if (status.playing) {
        out->state = status.paused ? MOS_AUDIO_PAUSED : MOS_AUDIO_PLAYING;
    } else if (status.error[0] != '\0') {
        /* The service keeps the last error until a successful play. */
        out->state = MOS_AUDIO_ERROR;
    } else {
        out->state = MOS_AUDIO_IDLE;
    }
    out->position_ms = status.position_ms;
    out->duration_ms = status.duration_ms;
    out->source_rate = status.sample_rate;
    out->output_rate = status.output_rate;
    out->route = audio_route_from_chip(status.route);
    out->volume = status.volume;
    out->track = s_audio_track; /* bounded copy, valid while the app is bound */
    return MOS_OK;
}

/* ---- service-owned audio session (P1-03 append) ------------------------- */

/* Same permission/cap rule as the audio group plus the session capability. */
static bool audio_session_allowed(void) {
    if ((s_permissions & MOS_PERM_AUDIO) == 0 ||
        (s_api.caps & (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION)) !=
            (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION)) {
        RT_LOGE("operation=audio_session stage=permission result=denied");
        return false;
    }
    return true;
}

static int32_t abi_audio_play_session(void* host, const char* path, const char* title,
                                      uint32_t source, uint32_t flags) {
    (void)host;
    if (!audio_session_allowed()) {
        return MOS_ERR_DENIED;
    }
    if (path == NULL || path[0] == '\0' ||
        source < (uint32_t)MOS_AUDIO_SOURCE_MUSIC ||
        source > (uint32_t)MOS_AUDIO_SOURCE_VOICE ||
        (flags & ~(uint32_t)MOS_AUDIO_LOOP) != 0) {
        RT_LOGE("operation=audio_session stage=args result=invalid");
        return MOS_ERR_INVALID;
    }
    char full[ABI_PATH_MAX];
    path_result_t resolved = audio_path(full, sizeof(full), path);
    if (resolved != PATH_OK) {
        return path_error(resolved);
    }
    int rc = mos_audio_session_play((mos_audio_source_t)source, full, title);
    if (rc != MOS_AUDIO_OK) {
        return audio_error(rc, "play_session");
    }
    snprintf(s_audio_track, sizeof(s_audio_track), "%s", path);
    rc = mos_audio_set_loop((flags & MOS_AUDIO_LOOP) != 0, 0);
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "loop");
}

static int32_t abi_audio_session_info(void* host, mos_audio_session_t* out,
                                      uint32_t out_size) {
    (void)host;
    if (!audio_session_allowed()) {
        return MOS_ERR_DENIED;
    }
    return mos_audio_session_get(out, out_size);
}

static int32_t abi_audio_restore_music(void* host) {
    (void)host;
    if (!audio_session_allowed()) {
        return MOS_ERR_DENIED;
    }
    int rc = mos_audio_session_restore_music();
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "restore_music");
}

static int32_t abi_audio_next(void* host) {
    (void)host;
    if (!audio_session_allowed()) {
        return MOS_ERR_DENIED;
    }
    int rc = mos_audio_session_next();
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "next");
}

static int32_t abi_audio_prev(void* host) {
    (void)host;
    if (!audio_session_allowed()) {
        return MOS_ERR_DENIED;
    }
    int rc = mos_audio_session_prev();
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "prev");
}

/* ---- service-owned audio queue (P1-03c append) --------------------------- */

/* Queue calls need the audio permission plus the session AND queue
 * capabilities (an old/P1-03a host advertises neither the cap nor the field). */
static bool audio_queue_allowed(void) {
    if ((s_permissions & MOS_PERM_AUDIO) == 0 ||
        (s_api.caps & (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION | MOS_CAP_AUDIO_QUEUE)) !=
            (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION | MOS_CAP_AUDIO_QUEUE)) {
        RT_LOGE("operation=audio_queue stage=permission result=denied");
        return false;
    }
    return true;
}

/* Bound-check app-supplied fixed-size queue strings before any libc path
 * helper scans them (the arrays need not be NUL-terminated by an old/malicious
 * app). Returns true when the content fits including the trailing NUL. */
static bool audio_queue_text_ok(const char* text, size_t max_content) {
    if (text == NULL) return false;
    size_t n = 0;
    while (n <= max_content && text[n] != '\0') ++n;
    return n <= max_content;
}

/* Resolve every entry path with the audio_play rules into a heap-owned copy
 * (the queue struct is ~10 KB; do not put two of them on a task stack). */
static int32_t abi_audio_queue_set(void* host, const mos_audio_queue_t* queue,
                                   uint32_t queue_size, uint32_t source, uint32_t flags) {
    (void)host;
    if (!audio_queue_allowed()) {
        return MOS_ERR_DENIED;
    }
    if (queue == NULL || queue_size < (uint32_t)sizeof(mos_audio_queue_t) ||
        queue->struct_size != (uint32_t)sizeof(mos_audio_queue_t) ||
        queue->struct_size != queue_size) {
        RT_LOGE("operation=audio_queue stage=args result=invalid");
        return MOS_ERR_INVALID;
    }
    if (queue->version != MOS_AUDIO_QUEUE_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    const uint32_t count = queue->count;
    const uint32_t start_index = queue->start_index;
    if (source < (uint32_t)MOS_AUDIO_SOURCE_MUSIC || source > (uint32_t)MOS_AUDIO_SOURCE_VOICE ||
        flags != 0 || count > MOS_AUDIO_QUEUE_MAX_ENTRIES ||
        (count > 0 && start_index >= count)) {
        RT_LOGE("operation=audio_queue stage=args result=invalid");
        return MOS_ERR_INVALID;
    }
    if (source == (uint32_t)MOS_AUDIO_SOURCE_VOICE) {
        return MOS_ERR_UNSUPPORTED;
    }
    mos_audio_queue_t* resolved = (mos_audio_queue_t*)mos_rt_alloc(sizeof(*resolved));
    if (resolved == NULL) {
        return MOS_ERR_NOMEM;
    }
    memcpy(resolved, queue, sizeof(*resolved));
    /* Only the validated count/index/flags survive the copy (an app thread may
     * otherwise race its own struct while the runtime resolves the entries). */
    resolved->count = count;
    resolved->start_index = start_index;
    resolved->flags = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (queue->paths[i][0] == '\0' ||
            !audio_queue_text_ok(queue->paths[i], MOS_AUDIO_QUEUE_PATH_MAX)) {
            mos_rt_free(resolved);
            return MOS_ERR_INVALID;
        }
        char full[MOS_AUDIO_QUEUE_PATH_MAX + 1];
        const path_result_t pr = audio_path(full, sizeof(full), queue->paths[i]);
        if (pr != PATH_OK) {
            mos_rt_free(resolved);
            return path_error(pr);
        }
        snprintf(resolved->paths[i], sizeof(resolved->paths[i]), "%s", full);
    }
    const int rc = mos_audio_session_queue_set((mos_audio_source_t)source, resolved, flags);
    mos_rt_free(resolved);
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "queue_set");
}

static int32_t abi_audio_queue_start(void* host, uint32_t source, uint32_t index) {
    (void)host;
    if (!audio_queue_allowed()) {
        return MOS_ERR_DENIED;
    }
    if (source < (uint32_t)MOS_AUDIO_SOURCE_MUSIC || source > (uint32_t)MOS_AUDIO_SOURCE_VOICE) {
        return MOS_ERR_INVALID;
    }
    if (source == (uint32_t)MOS_AUDIO_SOURCE_VOICE) {
        return MOS_ERR_UNSUPPORTED;
    }
    const int rc = mos_audio_session_queue_start((mos_audio_source_t)source, index);
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "queue_start");
}

static int32_t abi_audio_queue_info(void* host, mos_audio_queue_info_t* out, uint32_t out_size) {
    (void)host;
    if (!audio_queue_allowed()) {
        return MOS_ERR_DENIED;
    }
    return mos_audio_session_queue_info(out, out_size);
}

/* ---- public local-date/time snapshot (P1-09 append) -------------------- */

static int32_t abi_local_time_snapshot(void* host, mos_local_time_snapshot_t* out,
                                       uint32_t out_size) {
    (void)host;
    if ((s_api.caps & MOS_CAP_LOCAL_TIME) == 0) {
        RT_LOGE("operation=local_time stage=capability result=denied");
        return MOS_ERR_DENIED;
    }
    return mos_svc_time_snapshot(out, out_size);
}

/* ---- microphone capture (P1-04 append) -------------------------------- */

/* Manifest "microphone" (separate from "audio") plus the advertised
 * capability. The service advertises the cap only when it is initialized, so
 * an old/absent audio service leaves the field honest (DENIED via no cap; a
 * direct call likewise reports DENIED). */
static bool mic_allowed(void) {
    if ((s_permissions & MOS_PERM_MICROPHONE) == 0 ||
        (s_api.caps & MOS_CAP_MICROPHONE) == 0) {
        RT_LOGE("operation=microphone stage=permission result=denied");
        return false;
    }
    return true;
}

/* Capture writes only into the public user area, so the wrapper requires the
 * "user/" prefix, "user-write" and the normal contained path validation before
 * the service sees the resolved SD path. */
static int32_t abi_audio_mic_start(void* host, const char* path, uint32_t flags) {
    (void)host;
    if (!mic_allowed()) {
        return MOS_ERR_DENIED;
    }
    if (path == NULL || path[0] == '\0' || flags != 0 ||
        !mos_path_user_prefix(path, NULL)) {
        RT_LOGE("operation=microphone stage=args result=invalid");
        return MOS_ERR_INVALID;
    }
    char full[ABI_PATH_MAX];
    const path_result_t resolved =
        target_path(full, sizeof(full), path, "microphone", true, false);
    if (resolved != PATH_OK) {
        return path_error(resolved);
    }
    /* The first writer creates its user subfolder (Voice Notes ->
     * user/voicenotes); open failures are still reported by the service. */
    (void)make_parent(full);
    const int rc = mos_audio_capture_start(full, s_app_id, flags);
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "mic_start");
}

static int32_t abi_audio_mic_info(void* host, mos_microphone_info_t* out, uint32_t out_size) {
    (void)host;
    if (!mic_allowed()) {
        return MOS_ERR_DENIED;
    }
    return mos_audio_capture_info(out, out_size);
}

static int32_t abi_audio_mic_pause(void* host, bool paused) {
    (void)host;
    if (!mic_allowed()) {
        return MOS_ERR_DENIED;
    }
    const int rc = mos_audio_capture_pause(paused);
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "mic_pause");
}

static int32_t abi_audio_mic_stop(void* host) {
    (void)host;
    if (!mic_allowed()) {
        return MOS_ERR_DENIED;
    }
    const int rc = mos_audio_capture_stop();
    return rc == MOS_AUDIO_OK ? MOS_OK : audio_error(rc, "mic_stop");
}

/* ------------------------------------------------------- reading context */

/* Least shared-area permission is user-read (user-write implies read in
 * mos_user_access); no new manifest permission is invented. Both the
 * manifest permission and MOS_CAP_READING_CONTEXT are required, matching
 * the audio group gate. */
static bool reading_context_allowed(void) {
    if (!mos_user_access(s_permissions, false) ||
        (s_api.caps & MOS_CAP_READING_CONTEXT) == 0) {
        RT_LOGE("operation=reading_context stage=permission result=denied");
        return false;
    }
    return true;
}

static int32_t abi_reading_context_get(void* host, mos_reading_context_t* out,
                                       uint32_t out_size) {
    (void)host;
    if (!reading_context_allowed()) {
        return MOS_ERR_DENIED;
    }
    return mos_reading_context_copy(out, out_size);
}

/* ------------------------------------------------------------ typed intents */

static bool intents_cap_ok(void) {
    if (!mos_intents_ready() || (s_api.caps & MOS_CAP_INTENTS) == 0) {
        RT_LOGE("operation=intent stage=capability result=unsupported");
        return false;
    }
    return true;
}

static int32_t abi_intent_submit(void* host, const mos_intent_t* intent,
                                 uint32_t intent_size, uint32_t* request_id_out) {
    (void)host;
    if (!intents_cap_ok()) return MOS_ERR_UNSUPPORTED;
    return (int32_t)mos_intents_submit_app(s_app_id, s_permissions, intent,
                                           intent_size, request_id_out);
}

static int32_t abi_intent_status(void* host, mos_intent_result_t* out,
                                 uint32_t out_size) {
    (void)host;
    if (!intents_cap_ok()) return MOS_ERR_UNSUPPORTED;
    return (int32_t)mos_intents_status_app(s_app_id, out, out_size);
}

static int32_t abi_intent_take(void* host, uint32_t request_id, mos_intent_t* out,
                               uint32_t out_size) {
    (void)host;
    if (!intents_cap_ok()) return MOS_ERR_UNSUPPORTED;
    return (int32_t)mos_intents_take_app(s_app_id, s_permissions, request_id, out,
                                         out_size);
}

static int32_t abi_intent_finish(void* host, uint32_t request_id, uint32_t outcome) {
    (void)host;
    if (!intents_cap_ok()) return MOS_ERR_UNSUPPORTED;
    return (int32_t)mos_intents_finish_app(s_app_id, s_permissions, request_id,
                                           outcome);
}

/* ------------------------------------------------------------- symbols */

extern uint64_t __udivdi3(uint64_t, uint64_t);
extern uint64_t __umoddi3(uint64_t, uint64_t);
extern int64_t __divdi3(int64_t, int64_t);
extern int64_t __moddi3(int64_t, int64_t);
extern int64_t __ashldi3(int64_t, int);
extern int64_t __ashrdi3(int64_t, int);
extern uint64_t __lshrdi3(uint64_t, int);
extern double __adddf3(double, double);
extern double __subdf3(double, double);
extern double __muldf3(double, double);
extern double __divdf3(double, double);
extern double __floatsidf(int);
extern double __floatunsidf(unsigned);
extern int __fixdfsi(double);
extern unsigned __fixunsdfsi(double);
extern int __eqdf2(double, double);
extern int __nedf2(double, double);
extern int __ltdf2(double, double);
extern int __ledf2(double, double);
extern int __gtdf2(double, double);
extern int __gedf2(double, double);
extern float __extendsfdf2(float);
extern float __truncdfsf2(double);

static const mos_elf_sym_t kSymbols[] = {
    {"memcpy", (void*)(uintptr_t)memcpy},
    {"memmove", (void*)(uintptr_t)memmove},
    {"memset", (void*)(uintptr_t)memset},
    {"memcmp", (void*)(uintptr_t)memcmp},
    {"memchr", (void*)(uintptr_t)memchr},
    {"strlen", (void*)(uintptr_t)strlen},
    {"strcmp", (void*)(uintptr_t)strcmp},
    {"strncmp", (void*)(uintptr_t)strncmp},
    {"strcpy", (void*)(uintptr_t)strcpy},
    {"strncpy", (void*)(uintptr_t)strncpy},
    {"strcat", (void*)(uintptr_t)strcat},
    {"strchr", (void*)(uintptr_t)strchr},
    {"strrchr", (void*)(uintptr_t)strrchr},
    {"strstr", (void*)(uintptr_t)strstr},
    {"strtol", (void*)(uintptr_t)strtol},
    {"snprintf", (void*)(uintptr_t)snprintf},
    {"vsnprintf", (void*)(uintptr_t)vsnprintf},
    {"abs", (void*)(uintptr_t)abs},
    {"qsort", (void*)(uintptr_t)qsort},
    {"__udivdi3", (void*)(uintptr_t)__udivdi3},
    {"__umoddi3", (void*)(uintptr_t)__umoddi3},
    {"__divdi3", (void*)(uintptr_t)__divdi3},
    {"__moddi3", (void*)(uintptr_t)__moddi3},
    {"__ashldi3", (void*)(uintptr_t)__ashldi3},
    {"__ashrdi3", (void*)(uintptr_t)__ashrdi3},
    {"__lshrdi3", (void*)(uintptr_t)__lshrdi3},
    {"__adddf3", (void*)(uintptr_t)__adddf3},
    {"__subdf3", (void*)(uintptr_t)__subdf3},
    {"__muldf3", (void*)(uintptr_t)__muldf3},
    {"__divdf3", (void*)(uintptr_t)__divdf3},
    {"__floatsidf", (void*)(uintptr_t)__floatsidf},
    {"__floatunsidf", (void*)(uintptr_t)__floatunsidf},
    {"__fixdfsi", (void*)(uintptr_t)__fixdfsi},
    {"__fixunsdfsi", (void*)(uintptr_t)__fixunsdfsi},
    {"__eqdf2", (void*)(uintptr_t)__eqdf2},
    {"__nedf2", (void*)(uintptr_t)__nedf2},
    {"__ltdf2", (void*)(uintptr_t)__ltdf2},
    {"__ledf2", (void*)(uintptr_t)__ledf2},
    {"__gtdf2", (void*)(uintptr_t)__gtdf2},
    {"__gedf2", (void*)(uintptr_t)__gedf2},
    {"__extendsfdf2", (void*)(uintptr_t)__extendsfdf2},
    {"__truncdfsf2", (void*)(uintptr_t)__truncdfsf2},
};

static const mos_elf_symtab_t kSymbolTable = {
    .syms = kSymbols,
    .count = sizeof(kSymbols) / sizeof(kSymbols[0]),
};

const mos_elf_symtab_t* mos_abi_symbol_table(void) {
    return &kSymbolTable;
}

/* ---------------------------------------------------------------- table */

void mos_abi_init(void) {
    mos_storage_replace_init();
    (void)mos_reading_context_init();
    (void)mos_intents_init();
    mos_intents_reset();
    memset(&s_api, 0, sizeof(s_api));
    s_app_id[0] = '\0';
    s_audio_track[0] = '\0';
    s_ui_installed = false;
    s_permissions = 0;
    s_api.abi_version = MOS_ABI_VERSION;
    s_api.struct_size = (uint32_t)sizeof(struct mos_api);
    s_base_caps = MOS_CAP_STORAGE | MOS_CAP_SHARED_FS | MOS_CAP_TASKS |
                  MOS_CAP_POWER | MOS_CAP_NOTIFY;
    recompute_caps();
    s_api.language = mos_rt_language();
    mos_rt_display_size(&s_api.width, &s_api.height);
    s_api.host_context = NULL;

    s_api.file_open = abi_file_open;
    s_api.file_read = abi_file_read;
    s_api.file_write = abi_file_write;
    s_api.file_seek = abi_file_seek;
    s_api.file_size = abi_file_size;
    s_api.file_close = abi_file_close;
    s_api.file_truncate = abi_file_truncate;
    s_api.file_remove = abi_file_remove;
    s_api.file_rename = abi_file_rename;
    s_api.dir_list = abi_dir_list;
    s_api.dir_create = abi_dir_create;
    s_api.shared_read = abi_shared_read;
    s_api.shared_read_at = abi_shared_read_at;

    s_api.time_epoch = abi_time_epoch;
    s_api.battery_percent = abi_battery_percent;
    s_api.notify = abi_notify;
    s_api.vibrate = abi_vibrate;
    s_api.keep_awake = abi_keep_awake;
    s_api.exit = abi_exit;
    s_api.setting_get = abi_setting_get;
    s_api.setting_set = abi_setting_set;

    s_api.task_spawn = abi_task_spawn;
    s_api.task_join = abi_task_join;
    s_api.mutex_create = abi_mutex_create;
    s_api.mutex_lock = abi_mutex_lock;
    s_api.mutex_unlock = abi_mutex_unlock;
    s_api.sleep_ms = abi_sleep_ms;

    s_api.http_request = abi_http_request;
    s_api.http_request_ex = abi_http_request_ex;
    s_api.secret_set = mos_abi_secret_set;
    s_api.secret_get = mos_abi_secret_get;
    s_api.secret_remove = mos_abi_secret_remove;

    s_api.audio_play = abi_audio_play;
    s_api.audio_pause = abi_audio_pause;
    s_api.audio_resume = abi_audio_resume;
    s_api.audio_stop = abi_audio_stop;
    s_api.audio_seek_ms = abi_audio_seek_ms;
    s_api.audio_volume = abi_audio_volume;
    s_api.audio_route = abi_audio_route;
    s_api.audio_info = abi_audio_info;
    s_api.reading_context_get = abi_reading_context_get;
    s_api.intent_submit = abi_intent_submit;
    s_api.intent_status = abi_intent_status;
    s_api.intent_take = abi_intent_take;
    s_api.intent_finish = abi_intent_finish;
    s_api.audio_play_session = abi_audio_play_session;
    s_api.audio_session_info = abi_audio_session_info;
    s_api.audio_restore_music = abi_audio_restore_music;
    s_api.audio_next = abi_audio_next;
    s_api.audio_prev = abi_audio_prev;
    s_api.local_time_snapshot = abi_local_time_snapshot;
    s_api.audio_mic_start = abi_audio_mic_start;
    s_api.audio_mic_info = abi_audio_mic_info;
    s_api.audio_mic_pause = abi_audio_mic_pause;
    s_api.audio_mic_stop = abi_audio_mic_stop;
    s_api.audio_queue_set = abi_audio_queue_set;
    s_api.audio_queue_start = abi_audio_queue_start;
    s_api.audio_queue_info = abi_audio_queue_info;
    s_api.web_fetch = abi_web_fetch;
    s_api.web_fetch_cancel = abi_web_fetch_cancel;
    s_api.web_resolve_link = abi_web_resolve_link;
    s_api.web_clear_session = abi_web_clear_session;

    if (s_file_lock == NULL) {
        s_file_lock = xSemaphoreCreateMutex();
    }
    if (s_task_lock == NULL) {
        s_task_lock = xSemaphoreCreateMutex();
    }
    RT_LOGI("operation=abi stage=init size=%u caps=0x%llx",
            (unsigned)s_api.struct_size, (unsigned long long)s_api.caps);
}

struct mos_api* mos_abi_table(void) {
    return &s_api;
}

#define COPY_UI_FIELD(field)                                                   \
    do {                                                                       \
        if (offsetof(struct mos_api, field) + sizeof(s_api.field) <= ui_size) { \
            s_api.field = ui->field;                                           \
        }                                                                      \
    } while (0)

void mos_abi_set_ui_group(const struct mos_api* ui) {
    if (ui == NULL) {
        return;
    }
    uint32_t ui_size = ui->struct_size;
    if (ui_size > sizeof(s_api)) {
        ui_size = (uint32_t)sizeof(s_api);
    }
    /* core header fields */
    if (offsetof(struct mos_api, language) + sizeof(s_api.language) <= ui_size &&
        ui->language != NULL) {
        s_api.language = ui->language;
    }
    if (offsetof(struct mos_api, width) + sizeof(s_api.width) <= ui_size &&
        ui->width > 0) {
        s_api.width = ui->width;
    }
    if (offsetof(struct mos_api, height) + sizeof(s_api.height) <= ui_size &&
        ui->height > 0) {
        s_api.height = ui->height;
    }
    if (offsetof(struct mos_api, host_context) + sizeof(s_api.host_context) <=
            ui_size &&
        ui->host_context != NULL) {
        s_api.host_context = ui->host_context;
    }
    /* ui group */
    COPY_UI_FIELD(root);
    COPY_UI_FIELD(label);
    COPY_UI_FIELD(button);
    COPY_UI_FIELD(text_area);
    COPY_UI_FIELD(list);
    COPY_UI_FIELD(list_row_add);
    COPY_UI_FIELD(image);
    COPY_UI_FIELD(canvas);
    COPY_UI_FIELD(set_text);
    COPY_UI_FIELD(get_text);
    COPY_UI_FIELD(set_style);
    COPY_UI_FIELD(set_enabled);
    COPY_UI_FIELD(set_visible);
    COPY_UI_FIELD(set_rect);
    COPY_UI_FIELD(clear);
    COPY_UI_FIELD(destroy);
    COPY_UI_FIELD(invalidate);
    COPY_UI_FIELD(get_cursor);
    COPY_UI_FIELD(set_cursor);
    COPY_UI_FIELD(insert_text);
    COPY_UI_FIELD(replace_text);
    COPY_UI_FIELD(focus);
    COPY_UI_FIELD(show_keyboard);
    COPY_UI_FIELD(dialog_message);
    COPY_UI_FIELD(dialog_confirm);
    COPY_UI_FIELD(toast);
    /* text group */
    COPY_UI_FIELD(font_load);
    COPY_UI_FIELD(font_free);
    COPY_UI_FIELD(text_measure);
    COPY_UI_FIELD(text_wrap);
    /* canvas group */
    COPY_UI_FIELD(canvas_clear);
    COPY_UI_FIELD(canvas_pixel);
    COPY_UI_FIELD(canvas_line);
    COPY_UI_FIELD(canvas_rect);
    COPY_UI_FIELD(canvas_text);
    COPY_UI_FIELD(canvas_blit);
    COPY_UI_FIELD(canvas_commit);
    /* ABI 2.1, UI-owned. */
    COPY_UI_FIELD(display_refresh);
    COPY_UI_FIELD(font_count);
    COPY_UI_FIELD(font_name);
    COPY_UI_FIELD(font_available);
    /* ABI 2.2, UI-owned. */
    COPY_UI_FIELD(text_area_ex);

    s_ui_installed = true;
    recompute_caps();
    RT_LOGI("operation=abi stage=ui_group size=%u result=installed",
            (unsigned)ui->struct_size);
}

void mos_abi_bind_app(const char* id) {
    memset(s_app_id, 0, sizeof(s_app_id));
    if (id != NULL) {
        snprintf(s_app_id, sizeof(s_app_id), "%s", id);
    }
    s_audio_track[0] = '\0';
    const mos_app_record_t* record = mos_registry_find(id);
    s_permissions = record != NULL ? record->permissions : 0;
    recompute_caps();
    char data[ABI_PATH_MAX];
    mos_app_data_path(data, sizeof(data), s_app_id);
    mos_mkdir_p(data);
    (void)mos_storage_replace_recover_all();
    RT_LOGI("operation=abi stage=bind app=%s permissions=0x%x caps=0x%llx", s_app_id,
            (unsigned)s_permissions, (unsigned long long)s_api.caps);
}

bool mos_abi_tasks_active(void) {
    if (!s_task_lock) return false;
    xSemaphoreTake(s_task_lock, portMAX_DELAY);
    bool active = false;
    for (int i = 0; i < ABI_MAX_TASKS; ++i) {
        if (s_tasks[i].used && !s_tasks[i].finished) {
            active = true;
            break;
        }
    }
    xSemaphoreGive(s_task_lock);
    return active;
}

void mos_abi_wait_tasks(uint32_t timeout_ms) {
    /* Only task_join may consume a worker's completion semaphore. */
    TickType_t start = xTaskGetTickCount();
    while (mos_abi_tasks_active() && xTaskGetTickCount() - start < pdMS_TO_TICKS(timeout_ms))
        vTaskDelay(1);
}

void mos_abi_release_app(void) {
    /* Close files the app forgot. */
    for (int i = 0; i < ABI_MAX_FILES; ++i) {
        if (s_files[i] != NULL) {
            RT_LOGW("operation=abi stage=release result=open_file_leaked");
            fclose(s_files[i]->file);
            mos_rt_free(s_files[i]);
            s_files[i] = NULL;
        }
    }
    /* Reclaim finished task slots; leave running ones tracked. */
    for (int i = 0; i < ABI_MAX_TASKS; ++i) {
        abi_task_t* task = &s_tasks[i];
        if (!task->used) {
            continue;
        }
        if (task->finished && task->done != NULL) {
            vSemaphoreDelete(task->done);
            task->done = NULL;
            task->used = false;
        }
    }
    for (int i = 0; i < ABI_MAX_MUTEXES; ++i) {
        if (s_mutex_pool[i] != NULL) {
            vSemaphoreDelete(s_mutex_pool[i]);
            s_mutex_pool[i] = NULL;
        }
    }
    /* Stop a foreground recording owned by the app being released (finalizes
     * its WAV). Playback sessions are not touched by app release. */
    if (s_app_id[0] != '\0') {
        mos_audio_capture_on_app_release(s_app_id);
    }
    /* Session cookies belong to the app that fetched them. A fetch still
     * running is cancelled; its jar is cleared by the next release or by
     * the app's own web_clear_session. */
    if (s_web_used && s_task_lock != NULL) {
        mos_http_web_cancel();
        if (web_clear_if_idle()) {
            s_web_used = false;
        }
    }
    /* Clear any orphaned queued request for the app being released (a routed
     * handler request survives shell navigation; see mos_intents.c). */
    if (s_app_id[0] != '\0') {
        mos_intents_on_app_released(s_app_id);
    }
    s_app_id[0] = '\0';
    s_permissions = 0;
    s_audio_track[0] = '\0';
    recompute_caps();
}

bool mos_abi_ui_installed(void) {
    return s_ui_installed;
}
