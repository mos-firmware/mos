/* SD hand-off between the VFS mount and the USB mass-storage gadget.
 * Private to services/usbdisk. */
#pragma once

#include <stdbool.h>

#include <sdmmc_cmd.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Release /sdcard and return the raw card for MSC.
 * Returns 0 on success (*out_card set), -1 when no card could be initialised
 * (the VFS is remounted before returning when that is still possible) or -2
 * when the VFS could not be unmounted. */
int usbdisk_sd_release(sdmmc_card_t** out_card);

/* Take the card back after MSC dropped it and remount /sdcard. Returns 0 when
 * the filesystem is mounted again. */
int usbdisk_sd_reclaim(void);

/* True while this module holds the SDMMC host (card out of the system). */
bool usbdisk_sd_released(void);

/* Short text for the status line when the last call failed ("no card",
 * "unmount failed", "mount failed"). Never NULL. */
const char* usbdisk_sd_detail(void);

#ifdef __cplusplus
}
#endif
