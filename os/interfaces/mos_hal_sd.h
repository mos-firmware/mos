#pragma once
/* SD card hand-off between the VFS mount at /sdcard and the USB mass-storage
 * gadget. Separate from mos_hal.h because it needs the sdmmc_card_t type,
 * which the host preview (and anything that only draws UI) must not pull in.
 *
 * Single owner: either this HAL (the /sdcard mount) or the gadget. Both calls
 * must run on one worker task, never on the UI thread.
 *
 *   release: unmounts /sdcard, re-initialises the card raw and returns it as
 *            *out_card. mos_hal_sd_ready() is false until reclaim.
 *   reclaim: frees the raw card and mounts /sdcard again.
 */
#include <sdmmc_cmd.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 0 on success; -1 when the card could not be re-initialised, -2 when nothing
 * was mounted. On failure the VFS mount is restored when possible. */
int mos_hal_sd_release_for_msc(sdmmc_card_t** out_card);

/* 0 when /sdcard is mounted again. */
int mos_hal_sd_reclaim_after_msc(void);

#ifdef __cplusplus
}
#endif
