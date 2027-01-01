/* SD arbitration for USB disk mode.
 *
 * The card has exactly one owner at a time: either the VFS mount at /sdcard or
 * the USB mass-storage gadget. The move is done by mos_hal (it owns the SDMMC
 * host, the DMA bounce buffer and the mount), so this file is only the adapter
 * the USB state machine talks to: it remembers which card is out and reports a
 * short failure reason.
 *
 * The earlier version carried a fallback that unregistered the VFS path itself
 * while the HAL had no hand-off; it leaked the HAL's card and bounce buffer
 * once per boot. That is gone now that mos_hal_sd_release_for_msc() /
 * mos_hal_sd_reclaim_after_msc() exist.
 */
#include <sdmmc_cmd.h>

#include "mos_hal_sd.h"
#include "usbdisk_sd.h"

static sdmmc_card_t* s_card;   /* non-NULL while the card is out of the system */
static const char* s_detail = "ok";

int usbdisk_sd_release(sdmmc_card_t** out_card) {
    if (out_card == NULL) return -2;
    *out_card = NULL;
    s_detail = "ok";

    sdmmc_card_t* card = NULL;
    if (mos_hal_sd_release_for_msc(&card) != 0 || card == NULL) {
        s_detail = "no card";
        return -1;
    }
    s_card = card;
    *out_card = card;
    return 0;
}

int usbdisk_sd_reclaim(void) {
    s_detail = "ok";
    s_card = NULL;
    if (mos_hal_sd_reclaim_after_msc() != 0) {
        s_detail = "mount failed";
        return -1;
    }
    return 0;
}

bool usbdisk_sd_released(void) { return s_card != NULL; }

const char* usbdisk_sd_detail(void) { return s_detail != NULL ? s_detail : "ok"; }
