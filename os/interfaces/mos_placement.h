/* Memory placement for large static state.
 *
 * MOS_PSRAM_BSS puts a zero-initialized static in external PSRAM when the
 * build enables CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY, and leaves it in
 * internal RAM otherwise (and on host builds). Use it only for task-level
 * state: never for data touched by an ISR, by DMA, or while the flash cache
 * is disabled. */
#pragma once

#if defined(ESP_PLATFORM)
#include "esp_attr.h"
#define MOS_PSRAM_BSS EXT_RAM_BSS_ATTR
#else
#define MOS_PSRAM_BSS
#endif
