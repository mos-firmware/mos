/* USB mass-storage gadget around the SD card: TinyUSB device stack + the MSC
 * storage instance + the S31 connector (analog switch) handling.
 * Private to services/usbdisk. */
#pragma once

#include <stdbool.h>

#include <sdmmc_cmd.h>
#include <sdkconfig.h>

/* One definition of "the gadget is compiled in", used by the API module too. */
#if CONFIG_TINYUSB_MSC_ENABLED && defined(CONFIG_IDF_TARGET_ESP32S31)
#define USBDISK_COMPILED_IN 1
#else
#define USBDISK_COMPILED_IN 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    USBDISK_MSC_EV_ATTACHED = 0,     /* host configured the device (enumeration done) */
    USBDISK_MSC_EV_DETACHED,         /* host unplugged or ejected the volume */
    USBDISK_MSC_EV_MOUNT_COMPLETE,   /* medium moved between host and app */
    USBDISK_MSC_EV_MOUNT_FAILED,     /* host still holds the medium / I/O busy */
    USBDISK_MSC_EV_FORMAT_REQUIRED,  /* card carries no filesystem the host can use */
} usbdisk_msc_event_t;

typedef void (*usbdisk_msc_event_cb_t)(usbdisk_msc_event_t event, int arg, void* ctx);

/* Called from the TinyUSB task: post to the worker, do not block. */
void usbdisk_msc_set_event_cb(usbdisk_msc_event_cb_t cb, void* ctx);

/* Install the MSC driver/storage and the device stack, route the connector to
 * the high-speed OTG PHY and expose the card to the host. On failure everything
 * created here is removed, the connector is routed back to USB Serial/JTAG and
 * the card is left untouched (the caller remounts the VFS). */
int usbdisk_msc_start(sdmmc_card_t* card);

/* Quiesce the USB task, uninstall the stack, delete the MSC storage and restore
 * the console PHY. Safe to call when nothing is running. */
int usbdisk_msc_stop(void);

/* Move the card between the host and the device while the gadget stays up. */
int usbdisk_msc_mount_host(void);
int usbdisk_msc_mount_device(void);

bool usbdisk_msc_running(void);

/* True while the host (not the device) owns the medium. */
bool usbdisk_msc_host_owns_card(void);

#ifdef __cplusplus
}
#endif
