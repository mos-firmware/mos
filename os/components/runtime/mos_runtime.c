/* Public runtime API: registry facade, install/remove, app lifecycle, crashes.
 * Contract: os/interfaces/mos_runtime.h */
#include <dirent.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "mos_hal.h"
#include "mos_audio_microphone.h"
#include "mos_rt.h"

#define RTC_MAGIC 0x4d4f5332u /* "MOS2" */
#define RTC_PHASE_LOADING 1
#define RTC_PHASE_RUNNING 2

typedef struct {
    uint32_t magic;
    uint32_t phase;
    char id[48];
} rtc_state_t;

RTC_NOINIT_ATTR static rtc_state_t s_rtc;

static mos_elf_image_t* s_image;
static char s_current_id[48];
static bool s_running;
static atomic_bool s_exit_requested;
static char s_crash[96];

static void rtc_mark(uint32_t phase, const char* id) {
    s_rtc.magic = RTC_MAGIC;
    s_rtc.phase = phase;
    memset(s_rtc.id, 0, sizeof(s_rtc.id));
    if (id != NULL) {
        snprintf(s_rtc.id, sizeof(s_rtc.id), "%s", id);
    }
}

static void rtc_clear(void) {
    s_rtc.magic = 0;
    s_rtc.phase = 0;
    s_rtc.id[0] = '\0';
}

void mos_runtime_set_crash(const char* reason) {
    snprintf(s_crash, sizeof(s_crash), "%s", reason != NULL ? reason : "unknown");
}

static void check_previous_crash(void) {
    if (s_rtc.magic != RTC_MAGIC) {
        return;
    }
    esp_reset_reason_t reason = esp_reset_reason();
    bool faulted = reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
                   reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT;
    char id[sizeof(s_rtc.id)];
    memcpy(id, s_rtc.id, sizeof(id));
    id[sizeof(id) - 1] = '\0';
    uint32_t phase = s_rtc.phase;
    rtc_clear();
    if (!faulted) {
        return;
    }
    if (phase == RTC_PHASE_RUNNING) {
        snprintf(s_crash, sizeof(s_crash), "app '%s' crashed (reset %d)", id,
                 (int)reason);
    } else if (phase == RTC_PHASE_LOADING) {
        snprintf(s_crash, sizeof(s_crash), "app '%s' failed while loading (reset %d)",
                 id, (int)reason);
    } else {
        snprintf(s_crash, sizeof(s_crash), "firmware fault (reset %d)", (int)reason);
    }
    RT_LOGE("operation=crash stage=recover app=%s reset=%d detail=%s", id, (int)reason,
            s_crash);
}

/* A package dropped on the card is installed on the next boot: the vendor's
 * "copy .mospkg and restart" flow, and the only way apps arrive on a device
 * with no store. Failures are logged and the file is left in place. Also
 * called after USB disk mode in case the user copied packages just now. */
static bool install_pending_one(const char* name) {
    char rel[192];
    char err[96] = {0};
    if (snprintf(rel, sizeof(rel), "%s/%s", MOS_RT_APPS_SUBDIR, name) >= (int)sizeof(rel)) {
        RT_LOGE("operation=install source=%s result=path_too_long", name);
        return false;
    }
    const int rc = mos_pkg_install(rel, err, sizeof(err));
    if (rc != MOS_OK) {
        RT_LOGE("operation=install source=%s result=%s", name, err[0] ? err : "failed");
        return false;
    }
    RT_LOGI("operation=install source=%s result=ok", name);
    /* Mark it done so the next boot does not reinstall it. A rename is
     * reversible and keeps the package on the card. */
    char path[192];
    char done[256];
    if (!mos_path_join(path, sizeof(path), mos_rt_sd_root(), rel) ||
        snprintf(done, sizeof(done), "%s.installed", path) >= (int)sizeof(done)) {
        RT_LOGW("operation=install source=%s stage=mark result=path_too_long", name);
        return false;
    }
    /* FatFS rename fails when the target exists, and a previous install
     * already left one there. */
    remove(done);
    if (rename(path, done) != 0) {
        RT_LOGW("operation=install source=%s stage=rename result=failed", name);
        return false;
    }
    return true;
}

static bool install_pending_body(const char* const* only_names, size_t only_count) {
    char apps_root[256];
    mos_apps_root_path(apps_root, sizeof(apps_root));
    if (apps_root[0] == '\0') {
        return false;
    }
    bool all_ok = true;
    if (only_names != NULL) {
        for (size_t i = 0; i < only_count; ++i) {
            if (!install_pending_one(only_names[i])) {
                all_ok = false;
            }
        }
        if (only_count > 0) {
            mos_registry_scan();
        }
        return all_ok;
    }
    DIR* dir = opendir(apps_root);
    if (dir == NULL) {
        return false;
    }
    /* Install creates entries in this directory, so take the list first. Room
     * for a full starter set in one pass. */
    char names[32][80];
    int count = 0;
    struct dirent* entry = NULL;
    while ((entry = readdir(dir)) != NULL && count < (int)(sizeof(names) / sizeof(names[0]))) {
        const char* dot = strrchr(entry->d_name, '.');
        if (dot == NULL || strcmp(dot, ".mospkg") != 0) {
            continue;
        }
        const size_t len = strlen(entry->d_name);
        if (len == 0 || len >= sizeof(names[count])) {
            continue;
        }
        memcpy(names[count], entry->d_name, len + 1);
        ++count;
    }
    closedir(dir);

    for (int i = 0; i < count; ++i) {
        if (!install_pending_one(names[i])) {
            all_ok = false;
        }
    }
    if (count > 0) {
        mos_registry_scan();
    }
    return all_ok;
}

/* The ROM's tinfl_decompress_mem_to_mem keeps its ~32 KB LZ dictionary on the
 * stack, so unpacking a package needs far more stack than any normal task.
 * Run the install on a dedicated task and give it room. */
typedef struct {
    SemaphoreHandle_t done;
    const char* const* names;
    size_t name_count;
    bool ok;
} install_task_arg_t;

static void install_task(void* arg) {
    install_task_arg_t* a = (install_task_arg_t*)arg;
    a->ok = install_pending_body(a->names, a->name_count);
    xSemaphoreGive(a->done);
    vTaskDeleteWithCaps(NULL);
}

bool mos_runtime_install_pending(const char* const* names, size_t name_count) {
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (done != NULL) {
        install_task_arg_t arg = {.done = done,
                                  .names = names,
                                  .name_count = name_count,
                                  .ok = false};
        /* The tinfl dictionary makes this a >48 KB stack. Keep it in PSRAM:
         * internal RAM is tight by the time the starter runs, and falling back
         * to the starter task's small stack overflows it. */
        static const uint32_t k_sizes[] = {72 * 1024, 56 * 1024, 48 * 1024};
        for (size_t i = 0; i < sizeof(k_sizes) / sizeof(k_sizes[0]); ++i) {
            if (xTaskCreatePinnedToCoreWithCaps(install_task, "mos_install", k_sizes[i], &arg, 5, NULL,
                                                tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
                xSemaphoreTake(done, portMAX_DELAY);
                const bool ok = arg.ok;
                vSemaphoreDelete(done);
                return ok;
            }
        }
        vSemaphoreDelete(done);
    }
    /* Keep the pending packages for a later boot. The caller's stack cannot
     * safely run tinfl even when the installer task allocation fails. */
    RT_LOGW("operation=install stage=task result=deferred");
    return false;
}

int mos_runtime_init(void) {
    s_image = NULL;
    s_running = false;
    s_exit_requested = false;
    s_current_id[0] = '\0';
    s_crash[0] = '\0';
    mos_abi_init();
    check_previous_crash();

    int rc = mos_hal_sd_mount();
    if (rc != 0 || !mos_hal_sd_ready()) {
        RT_LOGW("operation=runtime stage=sd result=not_ready");
        mos_registry_scan();
        return 0;
    }
    char apps_root[256];
    char shared_root[256];
    char user_root[256];
    mos_apps_root_path(apps_root, sizeof(apps_root));
    mos_shared_root_path(shared_root, sizeof(shared_root));
    mos_user_root_path(user_root, sizeof(user_root));
    if (apps_root[0] == '\0' || !mos_mkdir_p(apps_root)) {
        RT_LOGE("operation=runtime stage=apps_dir result=create_failed");
    }
    if (shared_root[0] == '\0' || !mos_mkdir_p(shared_root)) {
        RT_LOGE("operation=runtime stage=shared_dir result=create_failed");
    }
    /* The user area is a plain folder tree, also visible to the PC over USB MSC.
     * Create it so the first permitted app (or the user) finds it ready. */
    if (user_root[0] == '\0' || !mos_mkdir_p(user_root)) {
        RT_LOGE("operation=runtime stage=user_dir result=create_failed");
    }
    char catalog_root[256];
    mos_catalog_root_path(catalog_root, sizeof(catalog_root));
    if (catalog_root[0] == '\0' || !mos_mkdir_p(catalog_root)) {
        RT_LOGE("operation=runtime stage=catalog_dir result=create_failed");
    }
    /* Install anything the user copied to the card before the registry scan,
     * so the home screen lists it on this boot. */
    (void)mos_runtime_install_pending(NULL, 0);
    mos_registry_scan();
    RT_LOGI("operation=runtime stage=init apps=%d result=ok", mos_registry_count());
    return 0;
}

int mos_app_count(void) {
    return mos_registry_count();
}

bool mos_app_info(int32_t index, mos_app_info_t* out) {
    const mos_app_record_t* record = mos_registry_at(index);
    if (record == NULL || out == NULL) {
        return false;
    }
    *out = record->info;
    out->running = s_running && strcmp(s_current_id, record->info.id) == 0;
    return true;
}

const char* mos_app_running_id(void) {
    return s_running ? s_current_id : NULL;
}

/* A slow worker still executes from s_image and uses the global ABI.
 * Keep both until it returns, including when main failed after spawning it. */
static bool release_stopped_app(void) {
    if (s_running) return false;
    if (!s_image) return true;
    if (mos_abi_tasks_active()) return false;
    mos_abi_release_app();
    mos_elf_unload(s_image);
    s_image = NULL;
    s_current_id[0] = '\0';
    s_exit_requested = false;
    rtc_clear();
    return true;
}

static void stop_app(void) {
    mos_abi_wait_tasks(2000);
    s_running = false;
    if (!release_stopped_app()) {
        RT_LOGW("operation=close app=%s result=waiting_for_workers", s_current_id);
    }
}

bool mos_runtime_prepare_shutdown(void) { return release_stopped_app(); }

static int install_path_internal(const char* mospkg_path, char* err, size_t errlen) {
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    if (mospkg_path == NULL) {
        RT_LOGE("operation=install stage=path result=missing");
        return MOS_ERR_INVALID;
    }
    if (!release_stopped_app()) {
        RT_LOGE("operation=install stage=busy app=%s result=app_running", s_current_id);
        return MOS_ERR_BUSY;
    }
    int rc = mos_pkg_install(mospkg_path, err, errlen);
    if (rc != MOS_OK) {
        RT_LOGE("operation=install path=%s result=%s", mospkg_path,
                err != NULL && err[0] != '\0' ? err : "failed");
    }
    return rc;
}

int mos_app_install(const char* mospkg_path) {
    char err[96] = {0};
    return install_path_internal(mospkg_path, err, sizeof(err));
}

/* Asynchronous install for the shell picker. tinfl needs the large PSRAM
 * stack; state 0 = idle, 1 = running, 2 = finished. */
enum { INSTALL_STATE_IDLE = 0, INSTALL_STATE_RUNNING = 1, INSTALL_STATE_DONE = 2 };
static atomic_int s_install_state;
static int s_install_result;
static char s_install_message[96];

typedef struct {
    char path[192];
} install_job_t;

static void install_async_task(void* arg) {
    install_job_t* job = (install_job_t*)arg;
    char err[96] = {0};
    const int rc = install_path_internal(job->path, err, sizeof(err));
    if (rc != MOS_OK) {
        snprintf(s_install_message, sizeof(s_install_message), "%s",
                 err[0] ? err : "Install failed");
    } else {
        s_install_message[0] = '\0';
    }
    s_install_result = rc;
    mos_rt_free(job);
    atomic_store_explicit(&s_install_state, INSTALL_STATE_DONE, memory_order_release);
    vTaskDeleteWithCaps(NULL);
}

bool mos_app_install_start(const char* mospkg_path) {
    if (mospkg_path == NULL || !mos_path_valid_rel(mospkg_path)) {
        return false;
    }
    if (atomic_load_explicit(&s_install_state, memory_order_acquire) ==
        INSTALL_STATE_RUNNING) {
        return false;
    }
    install_job_t* job = (install_job_t*)mos_rt_alloc(sizeof(*job));
    if (job == NULL) {
        return false;
    }
    memset(job, 0, sizeof(*job));
    const int n = snprintf(job->path, sizeof(job->path), "%s", mospkg_path);
    if (n <= 0 || (size_t)n >= sizeof(job->path)) {
        mos_rt_free(job);
        return false;
    }
    s_install_result = MOS_OK;
    s_install_message[0] = '\0';
    atomic_store_explicit(&s_install_state, INSTALL_STATE_RUNNING, memory_order_release);
    static const uint32_t k_sizes[] = {72 * 1024, 56 * 1024, 48 * 1024};
    for (size_t i = 0; i < sizeof(k_sizes) / sizeof(k_sizes[0]); ++i) {
        if (xTaskCreatePinnedToCoreWithCaps(install_async_task, "mos_app_install",
                                            k_sizes[i], job, 5, NULL, tskNO_AFFINITY,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
            return true;
        }
    }
    atomic_store_explicit(&s_install_state, INSTALL_STATE_IDLE, memory_order_release);
    mos_rt_free(job);
    RT_LOGW("operation=install stage=task result=deferred");
    return false;
}

void mos_app_install_status(mos_app_install_status_t* out) {
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->busy = atomic_load_explicit(&s_install_state, memory_order_acquire) ==
                INSTALL_STATE_RUNNING;
    out->result = s_install_result;
    snprintf(out->message, sizeof(out->message), "%s", s_install_message);
}

/* Catalog scan also inflates package manifests, so run it on the same kind of
 * PSRAM-stack task as installs instead of the UI task. */
static atomic_int s_catalog_state;
static int s_catalog_count;
static mos_catalog_item_t* s_catalog_out;
static int s_catalog_cap;

static void catalog_async_task(void* arg) {
    (void)arg;
    int count = mos_catalog_scan(s_catalog_out, s_catalog_cap);
    if (count < 0) {
        count = 0;
    }
    s_catalog_count = count;
    atomic_store_explicit(&s_catalog_state, INSTALL_STATE_DONE, memory_order_release);
    vTaskDeleteWithCaps(NULL);
}

bool mos_catalog_scan_start(mos_catalog_item_t* out, int cap) {
    if (out == NULL || cap <= 0) {
        return false;
    }
    if (atomic_load_explicit(&s_catalog_state, memory_order_acquire) ==
        INSTALL_STATE_RUNNING) {
        return false;
    }
    s_catalog_out = out;
    s_catalog_cap = cap;
    s_catalog_count = 0;
    atomic_store_explicit(&s_catalog_state, INSTALL_STATE_RUNNING, memory_order_release);
    static const uint32_t k_sizes[] = {72 * 1024, 56 * 1024, 48 * 1024};
    for (size_t i = 0; i < sizeof(k_sizes) / sizeof(k_sizes[0]); ++i) {
        if (xTaskCreatePinnedToCoreWithCaps(catalog_async_task, "mos_catalog",
                                            k_sizes[i], NULL, 5, NULL, tskNO_AFFINITY,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
            return true;
        }
    }
    atomic_store_explicit(&s_catalog_state, INSTALL_STATE_IDLE, memory_order_release);
    RT_LOGW("operation=catalog stage=task result=deferred");
    return false;
}

void mos_catalog_scan_status(mos_catalog_status_t* out) {
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    const int state = atomic_load_explicit(&s_catalog_state, memory_order_acquire);
    out->busy = state == INSTALL_STATE_RUNNING;
    out->count = state == INSTALL_STATE_DONE ? s_catalog_count : 0;
}

int mos_app_remove(const char* id, bool keep_data) {
    if (id == NULL) {
        return MOS_ERR_INVALID;
    }
    if (!release_stopped_app() && strcmp(s_current_id, id) == 0) {
        RT_LOGE("operation=remove app=%s result=running", id);
        return MOS_ERR_BUSY;
    }
    char err[96] = {0};
    return mos_pkg_remove(id, keep_data, err, sizeof(err));
}

int mos_app_launch(const char* id) {
    if (id == NULL) {
        return MOS_ERR_INVALID;
    }
    if (!release_stopped_app()) {
        RT_LOGW("operation=launch stage=busy app=%s result=running", s_current_id);
        return MOS_ERR_BUSY;
    }
    const mos_app_record_t* record = mos_registry_find(id);
    if (record == NULL) {
        RT_LOGE("operation=launch stage=lookup app=%s result=missing", id);
        mos_runtime_set_crash("app is not installed");
        return MOS_ERR_INVALID;
    }
    char app_root[256];
    char binary_path[320];
    mos_app_root_path(app_root, sizeof(app_root), id);
    if (app_root[0] == '\0' ||
        !mos_path_join(binary_path, sizeof(binary_path), app_root, record->entry)) {
        RT_LOGE("operation=launch stage=path app=%s result=invalid", id);
        return MOS_ERR_INVALID;
    }
    rtc_mark(RTC_PHASE_LOADING, id);
    char err[96] = {0};
    mos_elf_image_t* image = NULL;
    if (mos_elf_load(binary_path, &image, err, sizeof(err)) != 0) {
        RT_LOGE("operation=launch stage=load app=%s result=%s", id, err);
        mos_runtime_set_crash(err);
        rtc_clear();
        return MOS_ERR_INVALID;
    }
    if (mos_elf_relocate(image, mos_abi_symbol_table(), err, sizeof(err)) != 0) {
        const char* missing = mos_elf_missing_symbol(image);
        if (missing != NULL) {
            RT_LOGE("operation=launch stage=relocate app=%s symbol=%s result=%s", id,
                    missing, err);
            snprintf(s_crash, sizeof(s_crash), "load: import '%s' is not supported",
                     missing);
        } else {
            RT_LOGE("operation=launch stage=relocate app=%s result=%s", id, err);
            mos_runtime_set_crash(err);
        }
        mos_elf_unload(image);
        rtc_clear();
        return MOS_ERR_UNSUPPORTED;
    }
    s_image = image;
    snprintf(s_current_id, sizeof(s_current_id), "%s", id);
    s_running = true;
    s_exit_requested = false;
    mos_abi_bind_app(id);
    rtc_mark(RTC_PHASE_RUNNING, id);
    RT_LOGI("operation=launch app=%s entry=%p result=starting", id,
            mos_elf_export(image, MOS_APP_MAIN_NAME));

    int rc = mos_elf_call_main(image, mos_abi_table(), err, sizeof(err));
    if (rc != 0) {
        RT_LOGE("operation=launch stage=main app=%s result=%d", id, rc);
        snprintf(s_crash, sizeof(s_crash), "app main returned %d", rc);
        stop_app();
        return MOS_ERR_INVALID;
    }
    RT_LOGI("operation=launch app=%s result=ok", id);
    return MOS_OK;
}

void mos_app_close(void) {
    if (!s_running) {
        return;
    }
    char id[48];
    snprintf(id, sizeof(id), "%s", s_current_id);
    void* pause = mos_elf_export(s_image, "mos_app_pause");
    if (pause != NULL) {
        RT_LOGI("operation=close stage=pause app=%s", id);
        ((void (*)(void*))pause)(mos_abi_table()->host_context);
    }
    stop_app();
    if (!s_image) RT_LOGI("operation=close app=%s result=ok", id);
}

void mos_runtime_latch_exit(void) {
    s_exit_requested = true;
}

bool mos_runtime_exit_requested(void) {
    return s_exit_requested;
}

void mos_runtime_suspend(void) {
    /* Foreground-only recording: system sleep finalizes any active capture.
     * Playback sessions are left to the shell/session policy. */
    mos_audio_capture_on_suspend();
    if (!s_running || s_image == NULL) {
        return;
    }
    void* pause = mos_elf_export(s_image, "mos_app_pause");
    if (pause != NULL) {
        ((void (*)(void*))pause)(mos_abi_table()->host_context);
    }
}

void mos_runtime_resume(void) {
    if (!s_running || s_image == NULL) {
        return;
    }
    void* resume = mos_elf_export(s_image, "mos_app_resume");
    if (resume != NULL) {
        ((void (*)(void*))resume)(mos_abi_table()->host_context);
    }
}

const struct mos_api* mos_runtime_api(void) {
    return mos_abi_table();
}

void mos_runtime_set_ui_group(const struct mos_api* ui) {
    mos_abi_set_ui_group(ui);
}

const char* mos_runtime_last_crash(void) {
    return s_crash[0] != '\0' ? s_crash : NULL;
}
