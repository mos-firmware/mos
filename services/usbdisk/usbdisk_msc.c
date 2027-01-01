/* USB mass-storage gadget: the SD card exposed to a PC over the USB-C port.
 *
 * Mirrors main/boards/common/storage/usb_virtual_disk.cc (the vendor's "virtual
 * U disk"), minus the UI, power policy and SD-card-manager plumbing:
 *
 *  - esp_tinyusb 2.x MSC with the raw sdmmc card as the medium, auto-mount off
 *    so this module owns the host/app hand-off,
 *  - explicit device/config/string descriptors: VID 0x303A, PID 0x4002,
 *    "Espressif" style MSC device, so Windows/Linux bind the mass-storage class
 *    driver with no INF,
 *  - ESP32-S31 specifics: the connector is shared by the USB Serial/JTAG PHY
 *    (console) and the high-speed UTMI OTG PHY through the ANA_SW analog switch
 *    (GPIO36). OTG needs ANA_SW low; the console needs it high, then the USJ
 *    pads are re-armed and the host re-enumerates the debug port.
 *
 * Teardown order matters: the TinyUSB task is parked (soft disconnect, then a
 * deferred function runs inside that task and suspends it) before the stack is
 * uninstalled, so no MSC read/write is aborted mid-transfer.
 */
#include <stdatomic.h>
#include <string.h>

#include <driver/gpio.h>
#include <esp_err.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "mos_board.h"
#include "usbdisk_msc.h"

#define TAG "usbdisk.msc"

/* Only the Metalio 470 (ESP32-S31) is supported: it is the board with the HS
 * UTMI OTG port and the analog switch. Other targets build the stubs below. */
#if CONFIG_TINYUSB_MSC_ENABLED && defined(CONFIG_IDF_TARGET_ESP32S31)

#include <class/msc/msc.h>
#include <device/usbd_pvt.h>
#include <hal/usb_serial_jtag_ll.h>
#include <tinyusb.h>
#include <tinyusb_default_config.h>
#include <tinyusb_msc.h>
#include <tusb.h>

#define USB_DISCONNECT_MS 250
#define USB_ROUTE_SETTLE_MS 100
#define USB_TEARDOWN_SETTLE_MS 150
#define USB_PARK_TIMEOUT_MS 2000
#define USB_PARK_RETRY_MS 1000
#define MSC_DELETE_RETRY_MS 2000
#define TUSB_TASK_STACK 4096
#define TUSB_TASK_PRIO 5

/* ----------------------------------------------------------------- descriptors -- */

enum {
    kItfNumMsc = 0,
    kItfNumTotal,
};

enum {
    kEdptMscOut = 0x01,
    kEdptMscIn = 0x81,
};

#define kDescTotalLen (TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN)

static const tusb_desc_device_t s_device_desc = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0x00,
    .bDeviceSubClass = 0x00,
    .bDeviceProtocol = 0x00,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x303A,
    .idProduct = 0x4002,
    .bcdDevice = 0x0100,
    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,
    .bNumConfigurations = 0x01,
};

static const uint8_t s_msc_fs_config_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, kItfNumTotal, 0, kDescTotalLen, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_MSC_DESCRIPTOR(kItfNumMsc, 0, kEdptMscOut, kEdptMscIn, 64),
};

static const uint8_t s_msc_hs_config_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, kItfNumTotal, 0, kDescTotalLen, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_MSC_DESCRIPTOR(kItfNumMsc, 0, kEdptMscOut, kEdptMscIn, 512),
};

static const char* s_string_desc[] = {
    (const char[]){0x09, 0x04}, /* language: en-US */
    "Mos",
    "Mos USB disk",
    "123456",
    "Mos MSC",
};

/* --------------------------------------------------------------------- state -- */

static tinyusb_msc_storage_handle_t s_storage;
static atomic_bool s_gadget_active;
static atomic_bool s_host_owns_card;
static atomic_int s_stop_state; /* 0 running, 1 requested, 2 parked */
static usbdisk_msc_event_cb_t s_event_cb;
static void* s_event_ctx;

static void notify(usbdisk_msc_event_t event, int arg) {
    usbdisk_msc_event_cb_t cb = s_event_cb;
    if (cb != NULL) {
        cb(event, arg, s_event_ctx);
    }
}

/* ------------------------------------------------------------ S31 connector -- */

static void ana_sw_set(bool high) {
    /* Level first, then direction: a momentary low on GPIO36 drops USB. */
    static bool s_ready;
    if (!s_ready) {
        gpio_reset_pin(MOS_ANA_SW);
        gpio_set_level(MOS_ANA_SW, high ? 1 : 0);
        gpio_set_direction(MOS_ANA_SW, GPIO_MODE_OUTPUT);
        s_ready = true;
    }
    gpio_set_level(MOS_ANA_SW, high ? 1 : 0);
}

/* Connector -> HS UTMI (device/gadget). The console is off the wire from here. */
static void phy_to_otg(void) {
    ESP_LOGI(TAG, "USB PHY: HS UTMI OTG (USB Serial/JTAG console is disconnected)");
}

/* Connector -> USB Serial/JTAG (console). Let the host see the device drop
 * before the lines move, then re-arm the USJ pads so the port enumerates again. */
static void phy_to_usj(void) {
    usb_serial_jtag_ll_enable_bus_clock(true);
    usb_serial_jtag_ll_phy_enable_pad(false);
    ana_sw_set(true);
    vTaskDelay(pdMS_TO_TICKS(USB_DISCONNECT_MS));
    usb_serial_jtag_ll_phy_set_defaults();
    usb_serial_jtag_ll_phy_enable_pad(true);
    vTaskDelay(pdMS_TO_TICKS(USB_ROUTE_SETTLE_MS));
    ESP_LOGI(TAG, "USB PHY: USB Serial/JTAG restored");
}

/* ------------------------------------------------------------------- callbacks -- */

static void storage_event_cb(tinyusb_msc_storage_handle_t handle, tinyusb_msc_event_t* event, void* arg) {
    (void)handle;
    (void)arg;
    if (event == NULL) {
        return;
    }
    switch (event->id) {
        case TINYUSB_MSC_EVENT_FORMAT_REQUIRED:
            ESP_LOGE(TAG, "card has no usable filesystem (format refused)");
            notify(USBDISK_MSC_EV_FORMAT_REQUIRED, 0);
            break;
        case TINYUSB_MSC_EVENT_MOUNT_FAILED:
            ESP_LOGE(TAG, "medium mount/unmount failed (host still holds it?)");
            notify(USBDISK_MSC_EV_MOUNT_FAILED, 0);
            break;
        case TINYUSB_MSC_EVENT_MOUNT_COMPLETE:
            s_host_owns_card = event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_USB;
            ESP_LOGI(TAG, "medium owner=%s", s_host_owns_card ? "host" : "device");
            notify(USBDISK_MSC_EV_MOUNT_COMPLETE, (int)event->mount_point);
            break;
        default:
            break;
    }
}

static void usb_event_cb(tinyusb_event_t* event, void* arg) {
    (void)arg;
    if (event == NULL) {
        return;
    }
    ESP_LOGI(TAG, "USB host %s", event->id == TINYUSB_EVENT_ATTACHED ? "attached" : "detached");
    notify(event->id == TINYUSB_EVENT_ATTACHED ? USBDISK_MSC_EV_ATTACHED : USBDISK_MSC_EV_DETACHED, 0);
}

/* ------------------------------------------------------------------ teardown -- */

/* Runs inside the TinyUSB task, after the two events queued so far are drained:
 * only then is it safe to suspend the task and uninstall the stack. */
static void park_task(void* arg) {
    (void)arg;
    if (atomic_load(&s_stop_state) != 1) {
        return;
    }
    if (tud_task_event_ready()) {
        usbd_defer_func(park_task, NULL, false);
        return;
    }
    atomic_store(&s_stop_state, 2);
    vTaskSuspend(NULL);
}

static bool quiesce_usb_task(uint32_t timeout_ms) {
    atomic_store(&s_stop_state, 1);
    tud_disconnect();
    usbd_defer_func(park_task, NULL, false);
    const TickType_t start = xTaskGetTickCount();
    while (atomic_load(&s_stop_state) != 2) {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(timeout_ms)) {
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

static void teardown_storage(void) {
    if (s_storage != NULL) {
        esp_err_t err = ESP_FAIL;
        const TickType_t start = xTaskGetTickCount();
        do {
            err = tinyusb_msc_delete_storage(s_storage);
            if (err == ESP_OK) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        } while (xTaskGetTickCount() - start < pdMS_TO_TICKS(MSC_DELETE_RETRY_MS));
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "delete storage failed: %s", esp_err_to_name(err));
        }
        s_storage = NULL;
    }
    (void)tinyusb_msc_uninstall_driver();
    s_host_owns_card = false;
}

/* --------------------------------------------------------------------- start -- */

static esp_err_t install_storage(sdmmc_card_t* card) {
    if (s_storage != NULL) {
        return ESP_OK;
    }

    tinyusb_msc_driver_config_t driver_cfg = {};
    driver_cfg.user_flags.auto_mount_off = 1; /* this module moves the medium */
    driver_cfg.callback = storage_event_cb;
    driver_cfg.callback_arg = NULL;
    esp_err_t err = tinyusb_msc_install_driver(&driver_cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "msc install driver failed: %s", esp_err_to_name(err));
        return err;
    }

    tinyusb_msc_storage_config_t cfg = {};
    cfg.mount_point = TINYUSB_MSC_STORAGE_MOUNT_APP; /* device keeps the FS until the host is ready */
    cfg.fat_fs.base_path = (char*)MOS_SD_MOUNT_POINT;
    cfg.fat_fs.config.format_if_mount_failed = false;
    cfg.fat_fs.config.max_files = 5;
    cfg.fat_fs.do_not_format = true;
    cfg.medium.card = card;

    err = tinyusb_msc_new_storage_sdmmc(&cfg, &s_storage);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "msc new storage failed: %s", esp_err_to_name(err));
        s_storage = NULL;
        (void)tinyusb_msc_uninstall_driver();
        return err;
    }
    return ESP_OK;
}

int usbdisk_msc_start(sdmmc_card_t* card) {
    if (card == NULL) {
        return -1;
    }
    if (atomic_load(&s_gadget_active)) {
        return 0;
    }

    esp_err_t err = install_storage(card);
    if (err != ESP_OK) {
        return -1;
    }

    tinyusb_config_t tusb_cfg = TINYUSB_CONFIG_HIGH_SPEED(usb_event_cb, NULL);
    tusb_cfg.task = TINYUSB_TASK_CUSTOM(TUSB_TASK_STACK, TUSB_TASK_PRIO, 0);
    tusb_cfg.descriptor.device = &s_device_desc;
    tusb_cfg.descriptor.full_speed_config = s_msc_fs_config_desc;
    tusb_cfg.descriptor.high_speed_config = s_msc_hs_config_desc;
    tusb_cfg.descriptor.string = s_string_desc;
    tusb_cfg.descriptor.string_count = sizeof(s_string_desc) / sizeof(s_string_desc[0]);

    err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb driver install failed: %s", esp_err_to_name(err));
        teardown_storage();
        return -1;
    }

    /* Clean attach: drop the line while the medium and the switch settle. */
    tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(USB_DISCONNECT_MS));
    phy_to_otg();
    ana_sw_set(false);
    vTaskDelay(pdMS_TO_TICKS(USB_ROUTE_SETTLE_MS));

    err = tinyusb_msc_set_storage_mount_point(s_storage, TINYUSB_MSC_STORAGE_MOUNT_USB);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "hand card to host failed: %s", esp_err_to_name(err));
        (void)tinyusb_driver_uninstall();
        phy_to_usj();
        teardown_storage();
        return -1;
    }

    atomic_store(&s_gadget_active, true);
    atomic_store(&s_stop_state, 0);
    tud_connect();
    ESP_LOGI(TAG, "gadget up: card exposed to the host");
    return 0;
}

int usbdisk_msc_stop(void) {
    if (!atomic_load(&s_gadget_active)) {
        teardown_storage();
        return 0;
    }

    bool parked = quiesce_usb_task(USB_PARK_TIMEOUT_MS);
    if (!parked) {
        ESP_LOGW(TAG, "USB task busy after %d ms; retrying", USB_PARK_TIMEOUT_MS);
        tud_disconnect();
        parked = quiesce_usb_task(USB_PARK_RETRY_MS);
    }
    if (!parked) {
        /* A write is stuck in the card. Tearing down can lose that sector, but
         * the alternative is leaving the device without a filesystem. */
        ESP_LOGE(TAG, "USB task did not park; forcing teardown");
        atomic_store(&s_stop_state, 0);
    }

    const esp_err_t err = tinyusb_driver_uninstall();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb uninstall failed: %s", esp_err_to_name(err));
    }
    atomic_store(&s_stop_state, 0);
    atomic_store(&s_gadget_active, false);

    vTaskDelay(pdMS_TO_TICKS(USB_TEARDOWN_SETTLE_MS));
    phy_to_usj();

    teardown_storage();
    ESP_LOGI(TAG, "gadget down: card returned to the device");
    return err == ESP_OK ? 0 : -1;
}

int usbdisk_msc_mount_host(void) {
    if (!atomic_load(&s_gadget_active) || s_storage == NULL) {
        return -1;
    }
    const esp_err_t err = tinyusb_msc_set_storage_mount_point(s_storage, TINYUSB_MSC_STORAGE_MOUNT_USB);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount to host failed: %s", esp_err_to_name(err));
        return -1;
    }
    return 0;
}

int usbdisk_msc_mount_device(void) {
    if (!atomic_load(&s_gadget_active) || s_storage == NULL) {
        return -1;
    }
    const esp_err_t err = tinyusb_msc_set_storage_mount_point(s_storage, TINYUSB_MSC_STORAGE_MOUNT_APP);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount to device failed: %s", esp_err_to_name(err));
        return -1;
    }
    return 0;
}

bool usbdisk_msc_running(void) {
    return atomic_load(&s_gadget_active);
}

bool usbdisk_msc_host_owns_card(void) {
    return atomic_load(&s_host_owns_card);
}

void usbdisk_msc_set_event_cb(usbdisk_msc_event_cb_t cb, void* ctx) {
    s_event_ctx = ctx;
    s_event_cb = cb;
}

#else /* !CONFIG_TINYUSB_MSC_ENABLED || !S31 */

int usbdisk_msc_start(sdmmc_card_t* card) {
    (void)card;
    return -1;
}
int usbdisk_msc_stop(void) {
    return 0;
}
int usbdisk_msc_mount_host(void) {
    return -1;
}
int usbdisk_msc_mount_device(void) {
    return -1;
}
bool usbdisk_msc_running(void) {
    return false;
}
bool usbdisk_msc_host_owns_card(void) {
    return false;
}
void usbdisk_msc_set_event_cb(usbdisk_msc_event_cb_t cb, void* ctx) {
    (void)cb;
    (void)ctx;
}

#endif
