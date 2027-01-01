/* USB disk mode: public API, request queue, worker and the autotest hook.
 *
 * Everything that touches SD, FATFS or USB runs on the worker task, never on
 * the caller's (usually the LVGL) task. Callers only validate and queue.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "mos_board.h"
#include "mos_hal.h"
#include "mos_runtime.h"
#include "mos_usbdisk.h"
#include "usbdisk_msc.h"
#include "usbdisk_sd.h"

#define TAG "usbdisk"

#define WORKER_STACK 8192
#define WORKER_PRIO 4
#define QUEUE_DEPTH 8
#define APP_CLOSE_TIMEOUT_MS 3000
#define RECLAIM_ATTEMPTS 2
#define RECLAIM_RETRY_MS 500

#if defined(MOS_USBDISK_AUTOTEST)
#define AUTOTEST_ENTER_DELAY_MS 8000
#define AUTOTEST_DWELL_MS 60000
#endif

/* Optional peers. Declared here (weak) instead of including the shell/audio
 * headers so this component still links against stubs and the host harness. */
void mos_shell_home(void) __attribute__((weak));
bool mos_firmware_busy(void) __attribute__((weak));
int mos_audio_stop(void) __attribute__((weak));
/* services/fileshare: network transfer cannot run while the PC owns the card,
 * and the server must be down before /sdcard is unmounted. */
int mos_fileshare_stop(void) __attribute__((weak));

typedef enum {
    REQ_ENTER = 0,
    REQ_EXIT,
    REQ_HOST_ATTACHED,
    REQ_HOST_DETACHED,
} req_t;

static QueueHandle_t s_queue;
static TaskHandle_t s_worker;
static bool s_inited;

static atomic_int s_state = MOS_USBDISK_STATE_IDLE;
static atomic_int s_last_error;
static atomic_bool s_active;   /* MSC owns the card */
static atomic_bool s_pending;  /* a transition is queued or running */
static atomic_bool s_reclaim_pending; /* released card still needs a VFS mount */
static bool s_kept_awake;

/* Status text is rendered on the worker and handed to readers through two
 * buffers: the worker fills the idle one, then flips the live index. */
static char s_text[2][96];
static atomic_int s_text_live;

#if defined(MOS_USBDISK_AUTOTEST)
static void autotest_task(void* arg);
#endif
#if defined(MOS_USBDISK_KEY_TRIGGER)
static void key_task(void* arg);
#endif

/* ------------------------------------------------------------------- status -- */

static const char* state_name(mos_usbdisk_state_t state) {
    switch (state) {
        case MOS_USBDISK_STATE_IDLE:
            return "idle";
        case MOS_USBDISK_STATE_ENABLING:
            return "enabling";
        case MOS_USBDISK_STATE_ACTIVE:
            return "active";
        case MOS_USBDISK_STATE_WAITING:
            return "waiting";
        case MOS_USBDISK_STATE_DISABLING:
            return "disabling";
        case MOS_USBDISK_STATE_ERROR:
            return "error";
        case MOS_USBDISK_STATE_UNSUPPORTED:
        default:
            return "unsupported";
    }
}

static void publish(mos_usbdisk_state_t state, const char* text) {
    const int next = 1 - atomic_load(&s_text_live);
    snprintf(s_text[next], sizeof(s_text[next]), "%s", text != NULL ? text : "");
    atomic_store(&s_text_live, next);
    atomic_store(&s_state, (int)state);
}

static void set_state(mos_usbdisk_state_t state) {
    const char* text = "";
    switch (state) {
        case MOS_USBDISK_STATE_IDLE:
            text = "USB disk mode ready";
            break;
        case MOS_USBDISK_STATE_ENABLING:
            text = "Switching to USB disk...";
            break;
        case MOS_USBDISK_STATE_ACTIVE:
            text = "SD card is connected to the computer";
            break;
        case MOS_USBDISK_STATE_WAITING:
            text = "Waiting for the computer";
            break;
        case MOS_USBDISK_STATE_DISABLING:
            text = "Returning the SD card...";
            break;
        case MOS_USBDISK_STATE_UNSUPPORTED:
            text = "USB disk mode unavailable";
            break;
        case MOS_USBDISK_STATE_ERROR:
        default:
            text = "USB disk mode failed";
            break;
    }
    publish(state, text);
}

static void fail(int code, const char* text) {
    ESP_LOGE(TAG, "disk mode failed (%d): %s", code, text != NULL ? text : "");
    atomic_store(&s_last_error, code);
    const int next = 1 - atomic_load(&s_text_live);
    snprintf(s_text[next], sizeof(s_text[next]), "USB disk mode failed: %s", text != NULL ? text : "error");
    atomic_store(&s_text_live, next);
    atomic_store(&s_state, (int)MOS_USBDISK_STATE_ERROR);
}

/* ------------------------------------------------------------------ helpers -- */

static void keep_awake(bool on) {
    if (on == s_kept_awake) {
        return;
    }
    s_kept_awake = on;
    mos_hal_keep_awake(on);
}

static void stop_audio(void) {
    if (mos_audio_stop != NULL) {
        (void)mos_audio_stop();
    }
}

static void stop_fileshare(void) {
    if (mos_fileshare_stop != NULL) {
        (void)mos_fileshare_stop();
    }
}

/* Close the running app through the shell so the teardown happens on the UI
 * task (mos_app_close() unloads an ELF image and touches LVGL). */
static bool stop_apps(void) {
    if (mos_app_running_id() == NULL) {
        return true;
    }
    ESP_LOGI(TAG, "closing the running app (%s)", mos_app_running_id());
    if (mos_shell_home != NULL) {
        mos_shell_home();
    }
    const TickType_t start = xTaskGetTickCount();
    while (mos_app_running_id() != NULL) {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(APP_CLOSE_TIMEOUT_MS)) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return true;
}

static bool reclaim_sd(void) {
    for (int attempt = 0; attempt < RECLAIM_ATTEMPTS; ++attempt) {
        if (usbdisk_sd_reclaim() == 0) {
            atomic_store(&s_reclaim_pending, false);
            return true;
        }
        ESP_LOGW(TAG, "SD reclaim %d/%d failed: %s", attempt + 1, RECLAIM_ATTEMPTS, usbdisk_sd_detail());
        if (attempt + 1 < RECLAIM_ATTEMPTS) {
            vTaskDelay(pdMS_TO_TICKS(RECLAIM_RETRY_MS));
        }
    }
    return false;
}

/* ---------------------------------------------------------------- transitions -- */

static void do_enter(void) {
    if (atomic_load(&s_active)) {
        return;
    }
    set_state(MOS_USBDISK_STATE_ENABLING);

    /* A previous exit or failed start may have left the card unmounted.
     * Restore it before attempting another hand-off. */
    if (atomic_load(&s_reclaim_pending) && !reclaim_sd()) {
        fail(MOS_USBDISK_ERR_SD, usbdisk_sd_detail());
        return;
    }

    if (!stop_apps()) {
        fail(MOS_USBDISK_ERR_APP_RUNNING, "close the running app first");
        return;
    }
    stop_audio();
    /* The HTTP server holds /sdcard open through the VFS; stop it before the
     * unmount, not after. */
    stop_fileshare();

    sdmmc_card_t* card = NULL;
    const int rc = usbdisk_sd_release(&card);
    if (rc != 0) {
        fail(rc == -2 ? MOS_USBDISK_ERR_SD : MOS_USBDISK_ERR_NO_CARD, usbdisk_sd_detail());
        return;
    }
    atomic_store(&s_reclaim_pending, true);

    if (usbdisk_msc_start(card) != 0) {
        (void)usbdisk_msc_stop();
        const bool restored = reclaim_sd();
        if (!restored) {
            ESP_LOGE(TAG, "card not restored after MSC failure");
        }
        fail(restored ? MOS_USBDISK_ERR_MSC : MOS_USBDISK_ERR_SD,
             restored ? "USB stack failed, SD restored" : "USB stack failed, SD mount failed");
        return;
    }

    atomic_store(&s_active, true);
    keep_awake(true);
    set_state(MOS_USBDISK_STATE_ACTIVE);
    ESP_LOGI(TAG, "state=%s", state_name(MOS_USBDISK_STATE_ACTIVE));
}

static void do_exit(void) {
    if (!atomic_load(&s_active) && !usbdisk_msc_running() && !atomic_load(&s_reclaim_pending)) {
        set_state(MOS_USBDISK_STATE_IDLE);
        return;
    }
    set_state(MOS_USBDISK_STATE_DISABLING);

    (void)usbdisk_msc_stop();
    atomic_store(&s_active, false);

    if (!reclaim_sd()) {
        keep_awake(false);
        fail(MOS_USBDISK_ERR_SD, usbdisk_sd_detail());
        return;
    }
    keep_awake(false);
    set_state(MOS_USBDISK_STATE_IDLE);
    /* Packages copied from the PC install now instead of on the next boot. */
    (void)mos_runtime_install_pending(NULL, 0);
    ESP_LOGI(TAG, "state=%s", state_name(MOS_USBDISK_STATE_IDLE));
}

static void do_host_attached(void) {
    if (!atomic_load(&s_active) || !usbdisk_msc_running()) {
        return;
    }
    if (usbdisk_msc_host_owns_card()) {
        set_state(MOS_USBDISK_STATE_ACTIVE);
        return;
    }
    /* The user plugged the cable while using an app: the card cannot be handed
     * over under a running app, so close it first (or stay local). */
    if (!stop_apps()) {
        ESP_LOGW(TAG, "app did not close; keeping the card on the device");
        set_state(MOS_USBDISK_STATE_WAITING);
        return;
    }
    stop_audio();
    if (usbdisk_msc_mount_host() != 0) {
        set_state(MOS_USBDISK_STATE_WAITING);
        return;
    }
    ESP_LOGI(TAG, "host attached, card handed over");
    set_state(MOS_USBDISK_STATE_ACTIVE);
}

static void do_host_detached(void) {
    if (!atomic_load(&s_active) || !usbdisk_msc_running()) {
        return;
    }
    bool taken = false;
    for (int attempt = 0; attempt < 3 && !taken; ++attempt) {
        taken = usbdisk_msc_mount_device() == 0;
        if (!taken) {
            /* The host may still hold the medium for a moment after detaching. */
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
    if (!taken) {
        ESP_LOGW(TAG, "could not take the card back after detach");
        return;
    }
    ESP_LOGI(TAG, "host detached, card back on the device");
    set_state(MOS_USBDISK_STATE_WAITING);
    (void)mos_runtime_install_pending(NULL, 0);
}

/* -------------------------------------------------------------------- worker -- */

static void worker_task(void* arg) {
    (void)arg;
    req_t req;
    while (true) {
        if (xQueueReceive(s_queue, &req, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        switch (req) {
            case REQ_ENTER:
                do_enter();
                break;
            case REQ_EXIT:
                do_exit();
                break;
            case REQ_HOST_ATTACHED:
                do_host_attached();
                break;
            case REQ_HOST_DETACHED:
                do_host_detached();
                break;
            default:
                break;
        }
        if (uxQueueMessagesWaiting(s_queue) == 0) {
            atomic_store(&s_pending, false);
        }
    }
}

static void msc_event(usbdisk_msc_event_t event, int arg, void* ctx) {
    (void)arg;
    (void)ctx;
    req_t req;
    switch (event) {
        case USBDISK_MSC_EV_ATTACHED:
            req = REQ_HOST_ATTACHED;
            break;
        case USBDISK_MSC_EV_DETACHED:
            req = REQ_HOST_DETACHED;
            break;
        case USBDISK_MSC_EV_FORMAT_REQUIRED:
            ESP_LOGE(TAG, "the card has no filesystem the computer can use; no format was made");
            return;
        case USBDISK_MSC_EV_MOUNT_FAILED:
            atomic_store(&s_last_error, MOS_USBDISK_ERR_SD);
            return;
        case USBDISK_MSC_EV_MOUNT_COMPLETE:
        default:
            return;
    }
    (void)xQueueSend(s_queue, &req, 0);
}

static bool post(req_t req) {
    if (s_queue == NULL) {
        return false;
    }
    if (xQueueSend(s_queue, &req, 0) != pdTRUE) {
        ESP_LOGW(TAG, "queue full, dropping request %d", (int)req);
        return false;
    }
    return true;
}

/* --------------------------------------------------------------- public API -- */

void mos_usbdisk_init(void) {
    if (s_inited) {
        return;
    }
    s_inited = true;

    s_queue = xQueueCreate(QUEUE_DEPTH, sizeof(req_t));
    if (s_queue == NULL) {
        ESP_LOGE(TAG, "queue allocation failed");
        set_state(MOS_USBDISK_STATE_UNSUPPORTED);
        return;
    }
    usbdisk_msc_set_event_cb(msc_event, NULL);
    if (xTaskCreate(worker_task, "usbdisk", WORKER_STACK, NULL, WORKER_PRIO, &s_worker) != pdPASS) {
        ESP_LOGE(TAG, "worker task creation failed");
        vQueueDelete(s_queue);
        s_queue = NULL;
        set_state(MOS_USBDISK_STATE_UNSUPPORTED);
        return;
    }

    if (!mos_usbdisk_supported()) {
        ESP_LOGW(TAG, "USB disk mode not built in for this target");
        set_state(MOS_USBDISK_STATE_UNSUPPORTED);
    } else {
        set_state(MOS_USBDISK_STATE_IDLE);
        ESP_LOGI(TAG, "ready (%s)", MOS_SD_MOUNT_POINT);
    }

#if defined(MOS_USBDISK_AUTOTEST)
    if (xTaskCreate(autotest_task, "usbdisk_at", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "autotest task creation failed");
    }
#endif
#if defined(MOS_USBDISK_KEY_TRIGGER)
    if (xTaskCreate(key_task, "usbdisk_key", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "key trigger task creation failed");
    }
#endif
}

bool mos_usbdisk_supported(void) {
    return USBDISK_COMPILED_IN != 0;
}

int mos_usbdisk_enter(void) {
    if (mos_firmware_busy && mos_firmware_busy()) return MOS_USBDISK_ERR_BUSY;
    if (!mos_usbdisk_supported() || s_queue == NULL) {
        return MOS_USBDISK_ERR_UNSUPPORTED;
    }
    if (atomic_load(&s_active)) {
        return MOS_USBDISK_OK;
    }
    if (atomic_exchange(&s_pending, true)) {
        return MOS_USBDISK_ERR_BUSY;
    }
    if (!mos_hal_sd_ready() && !atomic_load(&s_reclaim_pending)) {
        atomic_store(&s_pending, false);
        fail(MOS_USBDISK_ERR_NO_CARD, "no SD card");
        return MOS_USBDISK_ERR_NO_CARD;
    }
    if (!post(REQ_ENTER)) {
        atomic_store(&s_pending, false);
        return MOS_USBDISK_ERR_BUSY;
    }
    return MOS_USBDISK_OK;
}

int mos_usbdisk_exit(void) {
    if (!mos_usbdisk_supported() || s_queue == NULL) {
        return MOS_USBDISK_ERR_UNSUPPORTED;
    }
    if (!atomic_load(&s_active) && !usbdisk_msc_running() && !atomic_load(&s_reclaim_pending)) {
        return MOS_USBDISK_ERR_NOT_ACTIVE;
    }
    if (atomic_exchange(&s_pending, true)) {
        return MOS_USBDISK_ERR_BUSY;
    }
    if (!post(REQ_EXIT)) {
        atomic_store(&s_pending, false);
        return MOS_USBDISK_ERR_BUSY;
    }
    return MOS_USBDISK_OK;
}

bool mos_usbdisk_active(void) {
    return atomic_load(&s_active);
}

mos_usbdisk_state_t mos_usbdisk_state(void) {
    return (mos_usbdisk_state_t)atomic_load(&s_state);
}

int mos_usbdisk_last_error(void) {
    return atomic_load(&s_last_error);
}

const char* mos_usbdisk_status_text(void) {
    return s_text[atomic_load(&s_text_live)];
}

bool mos_usbdisk_wait(uint32_t timeout_ms) {
    const TickType_t start = xTaskGetTickCount();
    while (atomic_load(&s_pending) || (s_queue != NULL && uxQueueMessagesWaiting(s_queue) != 0)) {
        if (timeout_ms != UINT32_MAX && xTaskGetTickCount() - start >= pdMS_TO_TICKS(timeout_ms)) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

/* ---------------------------------------------------------------- autotest -- */

#if defined(MOS_USBDISK_AUTOTEST)
static void autotest_task(void* arg) {
    (void)arg;
    ESP_LOGW(TAG, "autotest: disk mode in %d ms, out after %d ms", AUTOTEST_ENTER_DELAY_MS, AUTOTEST_DWELL_MS);
    vTaskDelay(pdMS_TO_TICKS(AUTOTEST_ENTER_DELAY_MS));

    const int rc = mos_usbdisk_enter();
    ESP_LOGW(TAG, "autotest: enter rc=%d", rc);
    vTaskDelay(pdMS_TO_TICKS(AUTOTEST_DWELL_MS));

    const int rc2 = mos_usbdisk_exit();
    ESP_LOGW(TAG, "autotest: exit rc=%d", rc2);
    (void)mos_usbdisk_wait(5000);
    ESP_LOGW(TAG, "autotest: done state=%s err=%d", state_name(mos_usbdisk_state()), mos_usbdisk_last_error());
    vTaskDelete(NULL);
}
#endif

#if defined(MOS_USBDISK_KEY_TRIGGER)
/* Bring-up only: polls the HAL key stream, which means it *steals* those events
 * from the shell (mos_hal_key_poll() has a single consumer). Never ship this. */
static void key_task(void* arg) {
    (void)arg;
    for (;;) {
        mos_hal_key_t key;
        while (mos_hal_key_poll(&key)) {
            if (!key.pressed) {
                continue;
            }
            ESP_LOGW(TAG, "key %d: disk mode %s", (int)key.id, mos_usbdisk_active() ? "off" : "on");
            if (mos_usbdisk_active()) {
                (void)mos_usbdisk_exit();
            } else {
                (void)mos_usbdisk_enter();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
#endif
