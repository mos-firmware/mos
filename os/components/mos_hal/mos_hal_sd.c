/* microSD on SDMMC slot 0, 4-bit, mounted at /sdcard.
 *
 * ESP32-S31 notes (same constraints the vendor storage stack works around):
 *  - the LCD/EPD path and SD share DMA; transfer buffers must be internal RAM,
 *  - the host needs a fixed internal bounce buffer for PSRAM user buffers,
 *  - CMD/DAT lines need the slot's internal pull-ups.
 *
 * Ownership: the card has exactly one owner. Either this layer (VFS mount at
 * /sdcard) or the USB mass-storage gadget. mos_hal_sd_release_for_msc() hands
 * the raw card over and mos_hal_sd_reclaim_after_msc() takes it back; while it
 * is out, mos_hal_sd_ready() is false. Mirrors the vendor's
 * SdCardManager::InitRawCardForMsc / RemountVfsFromCard sequence, including the
 * probing-clock retry, because the card must be re-initialised rather than
 * reusing the unmounted card (esp_vfs_fat_sdcard_unmount frees it).
 */
#include <stdlib.h>
#include <string.h>

#include <driver/gpio.h>
#include <driver/sdmmc_host.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <esp_vfs_fat.h>
#include <ff.h>
#include <diskio_sdmmc.h> /* needs ff.h */
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdmmc_cmd.h>
#include <stdio.h>

#include "mos_board.h"
#include "mos_hal.h"
#include "mos_hal_internal.h"
#include "mos_hal_sd.h"

#define TAG "mos_hal.sd"

#define SD_DMA_BUFFER_BYTES 4096
#define SD_DMA_ALIGNMENT    64
#define SD_MAX_FILES        12

/* First attempt at the probing clock, like the vendor: a warm card that was
 * just handed back may not accept the data clock on the first init. */
#define SD_INIT_FALLBACK_KHZ 100

static sdmmc_card_t* s_card;     /* card of the current VFS mount */
static sdmmc_card_t* s_released; /* raw card handed to MSC, owned here */
static void* s_dma_buffer;
static bool s_mounted;
static int s_locked_volume = -1;

static bool check_dma_buffer(int slot, const void* buffer, size_t size) {
    return esp_ptr_internal(buffer) && sdmmc_host_check_buffer_alignment(slot, buffer, size);
}

static void release_gpio_holds(void) {
    const gpio_num_t pins[] = {MOS_SD_CLK, MOS_SD_CMD, MOS_SD_D0, MOS_SD_D1, MOS_SD_D2, MOS_SD_D3};
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
        gpio_hold_dis(pins[i]);
    }
}

static void fill_slot(sdmmc_slot_config_t* slot) {
    *slot = (sdmmc_slot_config_t)SDMMC_SLOT_CONFIG_DEFAULT();
    slot->clk = MOS_SD_CLK;
    slot->cmd = MOS_SD_CMD;
    slot->d0 = MOS_SD_D0;
    slot->d1 = MOS_SD_D1;
    slot->d2 = MOS_SD_D2;
    slot->d3 = MOS_SD_D3;
    slot->width = 4;
    slot->flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
}

static bool prepare_dma(sdmmc_host_t* host) {
    /* ESP32-S31 data cache line is 64 B; the EPD LCD path uses AXI-GDMA with
     * the same alignment requirement. Keep the bounce buffer internal. */
    if (s_dma_buffer == NULL) {
        s_dma_buffer = heap_caps_aligned_alloc(SD_DMA_ALIGNMENT, SD_DMA_BUFFER_BYTES,
                                               MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (s_dma_buffer == NULL) {
            ESP_LOGE(TAG, "bounce buffer allocation failed (%d bytes)", SD_DMA_BUFFER_BYTES);
            return false;
        }
    }
    host->check_buffer_alignment = check_dma_buffer;
    host->dma_aligned_buffer = s_dma_buffer;
    host->unaligned_multi_block_rw_max_chunk_size = SD_DMA_BUFFER_BYTES / 512;
    return true;
}

static void deinit_host(const sdmmc_host_t* host) {
    if (host->flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
        if (host->deinit_p != NULL) host->deinit_p(host->slot);
    } else if (host->deinit != NULL) {
        host->deinit();
    }
}

static void free_dma(void) {
    heap_caps_free(s_dma_buffer);
    s_dma_buffer = NULL;
}

int mos_sd_mount(void) {
    if (s_mounted) {
        return 0;
    }

    release_gpio_holds();

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    if (!prepare_dma(&host)) {
        return -1;
    }

    sdmmc_slot_config_t slot;
    fill_slot(&slot);

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = SD_MAX_FILES,
        .allocation_unit_size = 16 * 1024,
    };

    ESP_LOGI(TAG, "mount width=4 CLK=%d CMD=%d D0=%d at %s", (int)MOS_SD_CLK, (int)MOS_SD_CMD, (int)MOS_SD_D0,
             MOS_SD_MOUNT_POINT);
    sdmmc_card_t* card = NULL;
    esp_err_t err = esp_vfs_fat_sdmmc_mount(MOS_SD_MOUNT_POINT, &host, &slot, &mount_cfg, &card);
    if (err != ESP_OK && card == NULL) {
        /* The data clock can fail on a card that was just released by the USB
         * gadget; retry once at 100 kHz like the vendor does. */
        ESP_LOGW(TAG, "mount failed (%s), retrying at %d kHz", esp_err_to_name(err), SD_INIT_FALLBACK_KHZ);
        host = (sdmmc_host_t)SDMMC_HOST_DEFAULT();
        host.max_freq_khz = SD_INIT_FALLBACK_KHZ;
        if (!prepare_dma(&host)) {
            return -1;
        }
        err = esp_vfs_fat_sdmmc_mount(MOS_SD_MOUNT_POINT, &host, &slot, &mount_cfg, &card);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount failed: %s", esp_err_to_name(err));
        if (card != NULL) {
            esp_vfs_fat_sdcard_unmount(MOS_SD_MOUNT_POINT, card);
        }
        free_dma();
        return -2;
    }

    s_card = card;
    s_mounted = true;
    sdmmc_card_print_info(stdout, card);
    ESP_LOGI(TAG, "mounted at %s", MOS_SD_MOUNT_POINT);
    return 0;
}

bool mos_sd_ready(void) {
    return s_mounted;
}

bool mos_sd_lock(void) {
    if (!s_mounted) {
        return s_released == NULL; /* not while a computer owns the card */
    }
    const BYTE volume = ff_diskio_get_pdrv_card(s_card);
    if (volume == 0xFF || !ff_mutex_take(volume)) {
        return false;
    }
    s_locked_volume = volume;
    return true;
}

void mos_sd_unlock(void) {
    if (s_locked_volume >= 0) {
        const int volume = s_locked_volume;
        s_locked_volume = -1;
        ff_mutex_give(volume);
    }
}

/* Probe the card without a filesystem, for the USB gadget. */
static int probe_raw(sdmmc_card_t** out) {
    *out = NULL;
    release_gpio_holds();

    sdmmc_card_t* card = calloc(1, sizeof(sdmmc_card_t));
    if (card == NULL) {
        ESP_LOGE(TAG, "card allocation failed");
        return -1;
    }

    sdmmc_slot_config_t slot;
    fill_slot(&slot);

    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; ++attempt) {
        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        if (attempt == 1) host.max_freq_khz = SD_INIT_FALLBACK_KHZ;
        if (!prepare_dma(&host)) {
            free(card);
            return -1;
        }
        err = host.init();
        if (err == ESP_ERR_INVALID_STATE) {
            deinit_host(&host);
            err = host.init();
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "host init failed: %s", esp_err_to_name(err));
            break;
        }
        err = sdmmc_host_init_slot(host.slot, &slot);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "slot init failed: %s", esp_err_to_name(err));
            deinit_host(&host);
            break;
        }
        err = sdmmc_card_init(&host, card);
        if (err == ESP_OK) break;
        deinit_host(&host);
        if (attempt == 0) {
            ESP_LOGW(TAG, "card init failed (%s), retrying at %d kHz", esp_err_to_name(err),
                     SD_INIT_FALLBACK_KHZ);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "raw card init failed: %s", esp_err_to_name(err));
        free(card);
        free_dma();
        return -1;
    }
    if (sdmmc_get_status(card) != ESP_OK) {
        ESP_LOGE(TAG, "card status failed");
        deinit_host(&card->host);
        free(card);
        free_dma();
        return -1;
    }
    ESP_LOGI(TAG, "raw card ready: %u sectors of %u B", (unsigned)card->csd.capacity,
             (unsigned)card->csd.sector_size);
    *out = card;
    return 0;
}

int mos_hal_sd_release_for_msc(sdmmc_card_t** out_card) {
    if (out_card == NULL) return -1;
    *out_card = NULL;
    if (!s_mounted || s_card == NULL) return -2;

    /* This frees the card (the VFS mount allocated it) and deinits the host. */
    const esp_err_t err = esp_vfs_fat_sdcard_unmount(MOS_SD_MOUNT_POINT, s_card);
    s_card = NULL;
    s_mounted = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "unmount for disk mode failed: %s", esp_err_to_name(err));
        free_dma();
        (void)mos_sd_mount();
        return -1;
    }
    /* The unmounted host owned the bounce buffer. */
    free_dma();

    if (probe_raw(&s_released) != 0) {
        s_released = NULL;
        if (mos_sd_mount() != 0) ESP_LOGE(TAG, "card not restored after a failed release");
        return -1;
    }
    *out_card = s_released;
    ESP_LOGI(TAG, "card released for USB disk mode");
    return 0;
}

int mos_hal_sd_reclaim_after_msc(void) {
    if (s_released != NULL) {
        deinit_host(&s_released->host);
        free(s_released);
        s_released = NULL;
    }
    free_dma();
    if (s_mounted) return 0;
    if (mos_sd_mount() != 0) {
        ESP_LOGE(TAG, "could not remount the card after disk mode");
        return -1;
    }
    ESP_LOGI(TAG, "card back on the device");
    return 0;
}
