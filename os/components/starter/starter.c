/* Starter apps: the packages that ship with the firmware.
 *
 * A brand-new device has an empty card and no store, so the home is an empty
 * grid. On the first boot after flashing, this component writes the embedded
 * packages to the card, installs them through the normal runtime (verify,
 * unpack, swap) and leaves a marker so it never runs again. After that the
 * card (or USB disk mode) is the only way apps arrive.
 */
#include <stdio.h>
#include <string.h>

#include <dirent.h>
#include <sys/stat.h>

#include <esp_log.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "mos_hal.h"
#include "mos_rt.h"
#include "mos_runtime.h"
#include "mos_starter.h"
#include "starter_complete.h"

#define TAG "mos.starter"
#define STARTER_PATH_MAX 256
#define STARTER_MARKER ".starter-done"
#define STARTER_MAX_PENDING 32
#define STARTER_PENDING_BYTES 4096u /* >=4 KB lets mos_rt_alloc prefer PSRAM */

typedef struct {
    char storage[STARTER_MAX_PENDING][96];
    const char* names[STARTER_MAX_PENDING];
} starter_pending_t;

_Static_assert(sizeof(starter_pending_t) <= STARTER_PENDING_BYTES,
               "starter pending list grew past its allocation");

extern const uint8_t starter_pack_start[] asm("_binary_starter_pack_start");
extern const uint8_t starter_pack_end[] asm("_binary_starter_pack_end");

static const char* marker_path(char* out, size_t cap, const char* root) {
    if (!mos_path_join(out, cap, root, MOS_RT_APPS_SUBDIR "/" STARTER_MARKER)) {
        return NULL;
    }
    return out;
}

/* The bundled set changes whenever apps are repacked (icons, fixes, new apps).
 * The marker carries a fingerprint of the pack so a device with apps installed
 * still picks up a newer bundle. */
static uint32_t pack_fingerprint(void) {
    const uint8_t* p = starter_pack_start;
    const uint8_t* end = starter_pack_end;
    uint32_t hash = 2166136261u;
    while (p < end) {
        hash ^= *p++;
        hash *= 16777619u;
    }
    return hash;
}

static bool write_marker(const char* root, uint32_t fingerprint) {
    char path[STARTER_PATH_MAX];
    if (marker_path(path, sizeof(path), root) == NULL) {
        return false;
    }
    FILE* f = fopen(path, "w");
    if (f == NULL) {
        return false;
    }
    fprintf(f, "%08x\n", (unsigned)fingerprint);
    fclose(f);
    return true;
}

static void starter_install_body(void) {
    if (!mos_hal_sd_ready()) {
        return;
    }
    const char* root = mos_rt_sd_root();
    if (root == NULL || root[0] == '\0') {
        return;
    }
    const uint32_t fingerprint = pack_fingerprint();
    char marker[STARTER_PATH_MAX];
    if (marker_path(marker, sizeof(marker), root) == NULL) {
        ESP_LOGE(TAG, "no marker path");
        return;
    }
    const starter_marker_state_t marker_state = starter_marker_state(marker, fingerprint);
    /* Nothing to do when the card already holds this exact bundle. */
    if (mos_app_count() > 0 && marker_state == STARTER_MARKER_MATCHES) {
        return;
    }
    /* With no marker this is a retry of an interrupted pack, so an entry that
     * already has a matching .installed file is a successful package and must
     * not be written or installed again. A differing marker is a pack update:
     * rewrite every entry then. */
    const bool retry_unrecorded = marker_state == STARTER_MARKER_ABSENT;

    const size_t total = (size_t)(starter_pack_end - starter_pack_start);
    if (total < 6) {
        ESP_LOGW(TAG, "no starter packages in this build");
        return;
    }

    char apps_root[STARTER_PATH_MAX];
    mos_apps_root_path(apps_root, sizeof(apps_root));
    if (apps_root[0] == '\0' || !mos_mkdir_p(apps_root)) {
        ESP_LOGE(TAG, "no apps directory");
        return;
    }

    starter_pending_t* pending = (starter_pending_t*)mos_rt_alloc(STARTER_PENDING_BYTES);
    if (pending == NULL) {
        ESP_LOGE(TAG, "no memory for starter package list");
        return;
    }
    int pending_count = 0;
    bool all_written = true;
    const uint8_t* p = starter_pack_start;
    const uint8_t* end = starter_pack_end;
    int written = 0;
    int kept = 0;
    while (p + 2 <= end) {
        uint16_t name_len = (uint16_t)(p[0] | (p[1] << 8));
        p += 2;
        if (name_len == 0 || p + name_len + 4 > end) {
            ESP_LOGE(TAG, "starter pack is corrupt");
            mos_rt_free(pending);
            return;
        }
        char name[96];
        if (name_len >= sizeof(name)) {
            ESP_LOGE(TAG, "starter name too long");
            mos_rt_free(pending);
            return;
        }
        memcpy(name, p, name_len);
        name[name_len] = '\0';
        p += name_len;
        const uint32_t size = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
                              ((uint32_t)p[3] << 24);
        p += 4;
        if (p + size > end) {
            ESP_LOGE(TAG, "starter entry overruns the pack");
            mos_rt_free(pending);
            return;
        }

        char path[STARTER_PATH_MAX];
        if (!mos_path_join(path, sizeof(path), apps_root, name)) {
            ESP_LOGE(TAG, "starter path too long: %s", name);
            all_written = false;
            p += size;
            continue;
        }
        if (!starter_package_needs_install(retry_unrecorded, path, p, size)) {
            ESP_LOGI(TAG, "already installed %s", name);
            ++kept;
            p += size;
            continue;
        }
        FILE* f = fopen(path, "wb");
        if (f == NULL) {
            ESP_LOGE(TAG, "cannot write %s", name);
            all_written = false;
            p += size;
            continue;
        }
        const size_t wrote = fwrite(p, 1, size, f);
        fclose(f);
        if (wrote != size) {
            ESP_LOGE(TAG, "short write %s (%u of %u)", name, (unsigned)wrote, (unsigned)size);
            all_written = false;
        } else if (pending_count >= STARTER_MAX_PENDING) {
            ESP_LOGE(TAG, "too many starter packages; leaving %s for the next boot", name);
            all_written = false;
        } else {
            int n = snprintf(pending->storage[pending_count], sizeof(pending->storage[0]), "%s", name);
            if (n < 0 || n >= (int)sizeof(pending->storage[0])) {
                ESP_LOGE(TAG, "starter name too long: %s", name);
                all_written = false;
            } else {
                pending->names[pending_count] = pending->storage[pending_count];
                ++pending_count;
                ++written;
            }
        }
        p += size;
    }

    bool all_installed = true;
    if (pending_count > 0) {
        ESP_LOGI(TAG, "wrote %d starter package(s), kept %d; installing", written, kept);
        all_installed = mos_runtime_install_pending(pending->names, (size_t)pending_count);
    } else if (kept > 0) {
        ESP_LOGI(TAG, "kept %d installed starter package(s)", kept);
    }
    mos_rt_free(pending);

    if (starter_can_record_fingerprint(all_written, all_installed)) {
        if (!write_marker(root, fingerprint)) {
            ESP_LOGW(TAG, "could not write the marker; starter will run again next boot");
        }
    } else {
        ESP_LOGW(TAG, "starter incomplete; marker not recorded; starter will run again next boot");
    }
}

/* The installer needs more stack than the main task has (the package reader
 * keeps several path buffers), so run it on its own task and wait for it, so
 * the shell still starts with the registry already filled. */
static void starter_task(void* arg) {
    SemaphoreHandle_t done = (SemaphoreHandle_t)arg;
    starter_install_body();
    ESP_LOGI(TAG, "stack left: %u bytes", (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    xSemaphoreGive(done);
    vTaskDelete(NULL);
}

void mos_starter_install(void) {
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (done == NULL) {
        starter_install_body();
        return;
    }
    if (xTaskCreate(starter_task, "mos_starter", 8192, done, 5, NULL) != pdPASS) {
        ESP_LOGW(TAG, "no task for the starter install; running inline");
        starter_install_body();
        vSemaphoreDelete(done);
        return;
    }
    xSemaphoreTake(done, portMAX_DELAY);
    vSemaphoreDelete(done);
}
