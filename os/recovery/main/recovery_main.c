/* mOS recovery: factory-slot updater for the reader+writer layout.
 *
 * mOS cannot overwrite the slot it runs from, so it saves the new image on SD,
 * records a request in NVS and erases otadata. The bootloader then starts this
 * app, which is the only writer of ota_0:
 *
 *   request pending  -> verify the saved image, write ota_0 (first sector last),
 *                       read it back, select ota_0, clear the request, restart.
 *   no request       -> verify ota_0 and select it.
 *   nothing bootable -> look for an mOS image on the SD card, forever.
 *
 * Failures never touch the reader or writer slots. The request is cleared only
 * after ota_0 is written and selected, so an interrupted update resumes here.
 * It has no display: progress and errors go to the serial console only. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <driver/gpio.h>
#include <driver/sdmmc_host.h>
#include <esp_heap_caps.h>
#include <esp_image_format.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <psa/crypto.h>
#include <sdmmc_cmd.h>

#include "firmware_core.h"
#include "firmware_layout.h"
#include "mos_board.h"

/* Same locations as os/components/firmware/mos_firmware.c. */
#define SOURCE_DIR MOS_SD_MOUNT_POINT "/firmwares"
#define CACHE_DIR MOS_SD_MOUNT_POINT "/metalio/e-ink/firmwares"
#define SD_DMA_BYTES 4096
#define SD_DMA_ALIGN 64
#define SD_FALLBACK_KHZ 100

static const char* TAG = "mos_recovery";
MOS_FIRMWARE_APP(MOS_FW_RECOVERY_ID, "mOS recovery", MOS_FW_DEVICE);

static void* s_dma;
static bool s_mounted;

/* SD on the S31: transfer buffers must be internal, DMA-aligned RAM. This mirrors
 * mos_hal_sd.c without pulling in the display stack. */
static bool check_dma_buffer(int slot, const void* buffer, size_t size) {
    return esp_ptr_internal(buffer) && sdmmc_host_check_buffer_alignment(slot, buffer, size);
}
static bool prepare_dma(sdmmc_host_t* host) {
    if (!s_dma) s_dma = heap_caps_aligned_alloc(SD_DMA_ALIGN, SD_DMA_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_dma) return false;
    host->check_buffer_alignment = check_dma_buffer;
    host->dma_aligned_buffer = s_dma;
    host->unaligned_multi_block_rw_max_chunk_size = SD_DMA_BYTES / 512;
    return true;
}
static bool mount_sd(void) {
    if (s_mounted) return true;
    const gpio_num_t pins[] = { MOS_SD_CLK, MOS_SD_CMD, MOS_SD_D0, MOS_SD_D1, MOS_SD_D2, MOS_SD_D3 };
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) gpio_hold_dis(pins[i]);
    for (int attempt = 0; attempt < 2; ++attempt) {
        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        if (attempt) host.max_freq_khz = SD_FALLBACK_KHZ;
        if (!prepare_dma(&host)) return false;
        sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
        slot.clk = MOS_SD_CLK;
        slot.cmd = MOS_SD_CMD;
        slot.d0 = MOS_SD_D0;
        slot.d1 = MOS_SD_D1;
        slot.d2 = MOS_SD_D2;
        slot.d3 = MOS_SD_D3;
        slot.width = 4;
        slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
        esp_vfs_fat_sdmmc_mount_config_t cfg = { .format_if_mount_failed = false, .max_files = 4,
                                                 .allocation_unit_size = 16 * 1024 };
        sdmmc_card_t* card = NULL;
        esp_err_t err = esp_vfs_fat_sdmmc_mount(MOS_SD_MOUNT_POINT, &host, &slot, &cfg, &card);
        if (err == ESP_OK) { s_mounted = true; ESP_LOGI(TAG, "SD mounted"); return true; }
        ESP_LOGW(TAG, "SD mount failed: %s", esp_err_to_name(err));
        if (card) esp_vfs_fat_sdcard_unmount(MOS_SD_MOUNT_POINT, card);
    }
    return false;
}

static bool file_read(void* ctx, uint32_t offset, void* out, size_t n) {
    FILE* f = ctx;
    if (!(offset & 0xffff)) vTaskDelay(1); /* keep the idle task and watchdog fed */
    return (ftell(f) == (long)offset || fseek(f, (long)offset, SEEK_SET) == 0) && fread(out, 1, n, f) == n;
}
static bool part_read(void* ctx, uint32_t offset, void* out, size_t n) {
    if (!(offset & 0xffff)) vTaskDelay(1);
    return esp_partition_read(ctx, offset, out, n) == ESP_OK;
}
static bool part_erase(void* ctx, uint32_t offset, size_t n) {
    bool ok = esp_partition_erase_range(ctx, offset, n) == ESP_OK;
    vTaskDelay(1);
    return ok;
}
static bool part_write(void* ctx, uint32_t offset, const void* data, size_t n) {
    bool ok = esp_partition_write(ctx, offset, data, n) == ESP_OK;
    vTaskDelay(1);
    return ok;
}
static bool part_verify(void* ctx) {
    const esp_partition_t* p = ctx;
    esp_partition_pos_t pos = { .offset = p->address, .size = p->size };
    esp_image_metadata_t meta;
    return esp_image_verify(ESP_IMAGE_VERIFY, &pos, &meta) == ESP_OK;
}
static bool sha_digest(fw_read_fn read, void* ctx, uint32_t length, uint8_t out[32]) {
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    uint8_t buf[1024];
    size_t produced = 0;
    bool ok = psa_crypto_init() == PSA_SUCCESS && psa_hash_setup(&hash, PSA_ALG_SHA_256) == PSA_SUCCESS;
    for (uint32_t pos = 0; ok && pos < length;) {
        size_t n = length - pos;
        if (n > sizeof(buf)) n = sizeof(buf);
        ok = read(ctx, pos, buf, n) && psa_hash_update(&hash, buf, n) == PSA_SUCCESS;
        pos += n;
    }
    if (ok) ok = psa_hash_finish(&hash, out, 32, &produced) == PSA_SUCCESS && produced == 32;
    psa_hash_abort(&hash);
    return ok;
}

static const esp_partition_t* mos_slot(void) {
    const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    return p && fw_part_is((fw_part_t){ p->address, p->size }, 0x10000, FW_TRIPLE_MOS) ? p : NULL;
}
static bool mos_valid(const esp_partition_t* p) {
    mos_fw_marker_t marker;
    return mos_fw_read_marker(p, &marker) && !strcmp(marker.id, MOS_FW_HOST_ID) &&
        mos_fw_device_matches(&marker, MOS_FW_DEVICE) && part_verify((void*)p);
}

/* NVS is shared with mOS. Never erase it to recover: an unreadable store simply
 * means there is no request. */
static bool load_request(fw_hostupd_t* r) {
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) { ESP_LOGW(TAG, "NVS unavailable (%s); no request", esp_err_to_name(err)); return false; }
    nvs_handle_t nvs;
    if (nvs_open("mos_fw", NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t n = sizeof(*r);
    bool ok = nvs_get_blob(nvs, FW_HOSTUPD_KEY, r, &n) == ESP_OK && n == sizeof(*r) && r->format == 1 &&
        r->size >= FW_SECTOR && r->size <= FW_TRIPLE_MOS;
    nvs_close(nvs);
    return ok;
}
static void clear_request(void) {
    nvs_handle_t nvs;
    if (nvs_open("mos_fw", NVS_READWRITE, &nvs) != ESP_OK) return;
    (void)nvs_erase_key(nvs, FW_HOSTUPD_KEY);
    (void)nvs_commit(nvs);
    nvs_close(nvs);
}
/* Select ota_0 first, then clear the request: a power loss in between boots mOS
 * (selected) or returns here with no request (and ota_0 valid), never a loop. */
static void commit_and_restart(const esp_partition_t* mos) {
    if (esp_ota_set_boot_partition(mos) != ESP_OK) { ESP_LOGE(TAG, "could not select ota_0"); return; }
    clear_request();
    ESP_LOGI(TAG, "starting mOS");
    esp_restart();
}

/* want_hash binds a saved copy to its request; null accepts any valid mOS image
 * (last-resort install from a hand-copied file). */
static bool install_image(const char* path, const uint8_t* want_hash, const esp_partition_t* mos) {
    ESP_LOGI(TAG, "checking %s", path);
    FILE* f = fopen(path, "rb");
    if (!f) { ESP_LOGW(TAG, "cannot open %s", path); return false; }
    fw_image_t image;
    bool ok = false;
    if (fseek(f, 0, SEEK_END) == 0) {
        long size = ftell(f);
        ok = size >= 0 && (unsigned long)size <= FW_TRIPLE_MOS &&
            fw_inspect(file_read, f, (uint32_t)size, FW_TRIPLE_MOS, true, sha_digest, &image);
    }
    if (ok && want_hash && memcmp(image.hash, want_hash, 32)) ok = false;
    if (ok) {
        ESP_LOGI(TAG, "writing %s (%u bytes) to ota_0", path, (unsigned)image.size);
        fw_target_t target = { (void*)mos, part_erase, part_write, part_read, part_verify };
        ok = fw_write(file_read, f, &image, FW_TRIPLE_MOS, sha_digest, &target);
    }
    fclose(f);
    ESP_LOGI(TAG, "%s: %s", path, ok ? "installed" : "rejected or failed");
    return ok;
}
static bool install_from_dir(const char* dir, const esp_partition_t* mos) {
    ESP_LOGI(TAG, "scanning %s", dir);
    DIR* d = opendir(dir);
    if (!d) { ESP_LOGW(TAG, "cannot open %s", dir); return false; }
    bool ok = false;
    unsigned tried = 0;
    struct dirent* e;
    while (!ok && tried < 16 && (e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n < 5 || e->d_name[0] == '.' || strcasecmp(e->d_name + n - 4, ".bin")) continue; /* FatFS reports short names in capitals */
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        ++tried;
        ok = install_image(path, NULL, mos);
    }
    closedir(d);
    return ok;
}

void app_main(void) {
    mos_fw_switch_begin();
    ESP_LOGI(TAG, "mOS recovery");
    const esp_partition_t* mos = mos_slot();
    if (!mos) {
        ESP_LOGE(TAG, "partition table is not the reader+writer layout; nothing to do");
        for (;;) vTaskDelay(portMAX_DELAY);
    }
    fw_hostupd_t request;
    if (load_request(&request)) {
        char path[160], hex[65];
        for (unsigned i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", request.hash[i]);
        snprintf(path, sizeof(path), CACHE_DIR "/%s.bin", hex);
        ESP_LOGI(TAG, "update requested: %s", path);
        /* A missing card gets about a minute; then the current mOS starts and the
         * request stays for the next attempt. */
        for (int i = 0; i < 30 && !mount_sd(); ++i) vTaskDelay(pdMS_TO_TICKS(2000));
        if (s_mounted && install_image(path, request.hash, mos)) commit_and_restart(mos);
        ESP_LOGE(TAG, "update not applied; keeping the current mOS if it is valid");
    }
    if (mos_valid(mos)) commit_and_restart(mos);
    ESP_LOGE(TAG, "no bootable mOS; looking for an image in " SOURCE_DIR " or " CACHE_DIR);
    for (;;) {
        if (mount_sd() && (install_from_dir(SOURCE_DIR, mos) || install_from_dir(CACHE_DIR, mos)))
            commit_and_restart(mos);
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}
