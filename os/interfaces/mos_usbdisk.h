#pragma once
/* USB disk mode: hand the microSD card to a PC over the USB-C cable as a USB
 * mass-storage device, so packages can be copied without pulling the card.
 *
 * Implemented by services/usbdisk (W35) with the esp_tinyusb MSC class and a
 * raw sdmmc card as the backing store. The S31 has two USB controller roles on
 * one connector (USB Serial/JTAG debug port and the HS UTMI OTG port) selected
 * by the ANA_SW pin; see "Console" below.
 *
 * Arbitration (the part callers must respect)
 * -------------------------------------------
 * While disk mode is active the card belongs to the *host*: /sdcard is not
 * mounted on the device and the HAL's mos_hal_sd_ready() is stale. Do not open
 * files, scan the registry, or start apps that read the SD until the state is
 * MOS_USBDISK_STATE_IDLE or MOS_USBDISK_STATE_WAITING again.
 *
 *   enter(): close the running app, unmount /sdcard, hand the raw card to MSC,
 *            switch the connector to the OTG PHY and connect.
 *   exit():  stop MSC, take the card back, remount /sdcard, then run
 *            mos_runtime_install_pending() so packages copied over USB install
 *            immediately (and the registry is rescanned by the installer).
 *
 * If the PC ejects/unplugs while the gadget stays up, the card is returned to
 * the device automatically (state WAITING), packages are installed then, and
 * the next attach takes it again.
 *
 * Console
 * -------
 * Switching the connector to the OTG PHY removes the USB-Serial-JTAG device:
 * Windows' "USB Serial Device (COMx)" disappears and nothing on it is logged
 * until disk mode exits and the PHY is restored. The build's primary console is
 * UART0 (CONFIG_ESP_CONSOLE_UART_DEFAULT, 115200), so ESP_LOGx output keeps
 * flowing there throughout. This module logs on entry/exit with the tag
 * "usbdisk"; nothing is logged while the card is owned by the host.
 *
 * Threading
 * ---------
 * Every call is safe from any task. enter()/exit() only validate and queue; the
 * transition runs on an internal worker task because it stops the app, moves
 * USB PHYs and waits for the host to release the medium. Use
 * mos_usbdisk_state(), mos_usbdisk_last_error() or mos_usbdisk_wait() to
 * observe the result.
 */
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Return values of enter()/exit(). "OK" means the request was accepted. */
#define MOS_USBDISK_OK 0
#define MOS_USBDISK_ERR_UNSUPPORTED (-1)  /* no MSC support in this build/target */
#define MOS_USBDISK_ERR_NO_CARD (-2)      /* no SD card mounted */
#define MOS_USBDISK_ERR_BUSY (-3)         /* a transition is already running */
#define MOS_USBDISK_ERR_APP_RUNNING (-4)  /* the app did not close in time */
#define MOS_USBDISK_ERR_SD (-5)           /* VFS unmount / remount failed */
#define MOS_USBDISK_ERR_MSC (-6)          /* USB/MSC bring-up failed; SD restored */
#define MOS_USBDISK_ERR_NOT_ACTIVE (-7)   /* exit() with nothing to stop */

typedef enum {
    MOS_USBDISK_STATE_IDLE = 0,   /* card is the device's; gadget not installed */
    MOS_USBDISK_STATE_ENABLING,   /* closing the app / bringing MSC up */
    MOS_USBDISK_STATE_ACTIVE,     /* PC owns the card (it may not be mounted yet) */
    MOS_USBDISK_STATE_WAITING,    /* gadget up, PC detached; card is the device's */
    MOS_USBDISK_STATE_DISABLING,  /* stopping MSC and remounting /sdcard */
    MOS_USBDISK_STATE_ERROR,      /* last transition failed; see last_error */
    MOS_USBDISK_STATE_UNSUPPORTED,
} mos_usbdisk_state_t;

/* Build the request queue. Call once from app_main before the shell; also starts
 * the autotest task when the component was built with -DMOS_USBDISK_AUTOTEST=ON. */
void mos_usbdisk_init(void);

/* True when this firmware can expose the card (target + MSC compiled in). */
bool mos_usbdisk_supported(void);

/* Queue disk mode on / off. See the state machine above. */
int mos_usbdisk_enter(void);
int mos_usbdisk_exit(void);

/* True from the moment the card is handed to MSC until it is taken back. */
bool mos_usbdisk_active(void);

mos_usbdisk_state_t mos_usbdisk_state(void);

/* Last transition result (0 = none since boot). */
int mos_usbdisk_last_error(void);

/* One line for the Settings row / status bar. Never NULL. */
const char* mos_usbdisk_status_text(void);

/* Block until the worker is idle (no transition queued or running). Returns
 * true when it went idle, false on timeout. For tests, the autotest and the
 * maintainer; the UI should not block on it. */
bool mos_usbdisk_wait(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
