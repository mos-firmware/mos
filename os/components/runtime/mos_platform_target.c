/* Device platform glue: logging, PSRAM allocation, cache sync, board info. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#if CONFIG_IDF_TARGET_ESP32S31
#include "esp32s31/rom/cache.h"
#include "soc/cache_reg.h"
extern void spi_flash_disable_interrupts_caches_and_other_cpu(void);
extern void spi_flash_enable_interrupts_caches_and_other_cpu(void);
#endif

#include "mos_hal.h"
#include "mos_rt.h"
#include "mos_services.h"

void mos_rt_log(int level, const char* fmt, ...) {
    char line[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    esp_log_level_t esp_level = ESP_LOG_INFO;
    if (level <= 1) {
        esp_level = ESP_LOG_ERROR;
    } else if (level == 2) {
        esp_level = ESP_LOG_WARN;
    }
    esp_log_write(esp_level, "runtime", "%s\n", line);
}

void* mos_rt_alloc(size_t bytes) {
    if (bytes == 0) {
        bytes = 1;
    }
    void* ptr = NULL;
    if (bytes >= 4096) {
        ptr = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (ptr == NULL) {
        ptr = heap_caps_malloc(bytes, MALLOC_CAP_DEFAULT);
    }
    return ptr;
}

void* mos_rt_alloc_exec(size_t bytes) {
    if (bytes == 0) {
        bytes = 1;
    }
    size_t span = (bytes + 63u) & ~(size_t)63u;
    uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#ifdef MALLOC_CAP_CACHE_ALIGNED
    caps |= MALLOC_CAP_CACHE_ALIGNED;
#endif
    /* ESP32-S31 can fetch instructions from PSRAM; the vendor loader uses the
     * same capability set (no MALLOC_CAP_EXEC region exists). */
    return heap_caps_malloc(span, caps);
}

void mos_rt_free(void* ptr) {
    heap_caps_free(ptr);
}

/* The return PC after disabling caches must itself be in internal RAM.
 * Keep this routine out of flash even with link-time optimization. */
void IRAM_ATTR __attribute__((noinline)) mos_rt_sync_exec(void* base, size_t bytes) {
#if CONFIG_IDF_TARGET_ESP32S31
    (void)base;
    (void)bytes;
    Cache_WriteBack_All(CACHE_MAP_L1_DCACHE);
    spi_flash_disable_interrupts_caches_and_other_cpu();
    Cache_Invalidate_All(CACHE_MAP_L1_ICACHE_MASK);
    spi_flash_enable_interrupts_caches_and_other_cpu();
    REG_CLR_BIT(CACHE_L1_ICACHE_CTRL_REG, CACHE_L1_ICACHE_SHUT_IBUS1);
#else
    (void)base;
    (void)bytes;
#endif
}

const char* mos_rt_sd_root(void) {
    const char* root = mos_hal_sd_root();
    return (root != NULL && root[0] != '\0') ? root : "/sdcard";
}

const char* mos_rt_language(void) {
    const char* language = mos_svc_language();
    return language != NULL ? language : "en-US";
}

void mos_rt_display_size(int32_t* width, int32_t* height) {
    int32_t w = 684;
    int32_t h = 1216;
    if (mos_hal_display_size(&w, &h) != 0) {
        w = 684;
        h = 1216;
    }
    if (width != NULL) {
        *width = w;
    }
    if (height != NULL) {
        *height = h;
    }
}
