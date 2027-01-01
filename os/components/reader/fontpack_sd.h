#pragma once
/* Reader font pack from the SD card, for layouts with no font_data partition
 * (partitions/mos-triple.csv). Implemented in font_loader_adapted.c. */
#include "infra/storage/sd_paths.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The same EFNT pack that is flashed to font_data on the stock layout. */
#define MOS_FONTPACK_SD_PATH SD_PATH_FONTS "/font.fontpack"
#define MOS_FONTPACK_MAX_BYTES (12u * 1024u * 1024u)

typedef enum {
    MOS_FONTSRC_OK = 0,   /* partition present, or pack loaded and waiting */
    MOS_FONTSRC_NO_CARD,  /* SD not mounted; retry when it is */
    MOS_FONTSRC_NO_FILE,  /* no font.fontpack on the card */
    MOS_FONTSRC_BAD_FILE, /* unreadable, wrong format or too large */
    MOS_FONTSRC_NO_MEMORY /* not enough PSRAM for the pack */
} mos_fontsrc_t;

/* Make a font pack ready for font_loader_init_flash(). Idempotent. With a
 * font_data partition it does nothing. Without one it reads the pack from SD
 * into PSRAM (a second or two, once). Does the SD I/O on the caller's thread and
 * changes no state when it fails, so a later call can succeed once the card or
 * file is there. Call it before fontpack_lv_ensure_ready(), whose own failure is
 * remembered for the rest of the boot. */
mos_fontsrc_t mos_fontsrc_prepare(void);

#ifdef __cplusplus
}
#endif
