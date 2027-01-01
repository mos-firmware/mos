// SPDX-License-Identifier: MIT
// ESP-IDF / mOS port of eBrowser platform layer.
#include "eBrowser/platform.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#else /* host preview / tests */
#include <time.h>
#endif

eb_platform_type_t eb_platform_detect(void) { return EB_PLATFORM_RTOS; }
const char *eb_platform_name(void) { return "RTOS (mOS)"; }

#ifdef ESP_PLATFORM
uint32_t eb_platform_tick_ms(void) {
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

void eb_platform_sleep_ms(uint32_t ms) {
    esp_rom_delay_us(ms * 1000U);
}

/* PSRAM only: a page must never spill into internal SRAM, which Wi-Fi/TLS need. */
void *eb_platform_alloc(size_t size) {
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

size_t eb_platform_available_memory(void) {
    return heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
}
#else
uint32_t eb_platform_tick_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

void eb_platform_sleep_ms(uint32_t ms) { (void)ms; }

void *eb_platform_alloc(size_t size) { return malloc(size); }

size_t eb_platform_available_memory(void) { return 64u << 20; }
#endif

void eb_platform_free(void *ptr) { free(ptr); }

bool eb_platform_file_exists(const char *path) {
    if (!path) return false;
    struct stat st;
    return stat(path, &st) == 0;
}

int eb_platform_read_file(const char *path, char **out_buf, size_t *out_len) {
    if (!path || !out_buf || !out_len) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0) { fclose(f); return -1; }
    char *buf = (char *)eb_platform_alloc((size_t)size + 1);
    if (!buf) { fclose(f); return -1; }
    size_t read = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[read] = 0;
    *out_buf = buf;
    *out_len = read;
    return 0;
}

bool eb_platform_open_url_in_system_browser(const char *url) {
    (void)url;
    return false;
}