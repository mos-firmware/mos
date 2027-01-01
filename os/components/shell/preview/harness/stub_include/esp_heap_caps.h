/*
 * Host stand-in for esp_heap_caps.h (device-only PSRAM allocator).
 *
 * shell_icons.c asks for the icon buffers in PSRAM and falls back to ordinary
 * 8-bit heap. On the host both are malloc() so the preview renders the same
 * bytes from a plain heap.
 */
#pragma once

#include <stddef.h>
#include <stdlib.h>

#ifndef MALLOC_CAP_SPIRAM
#define MALLOC_CAP_SPIRAM 0
#endif
#ifndef MALLOC_CAP_8BIT
#define MALLOC_CAP_8BIT 0
#endif
#ifndef MALLOC_CAP_DEFAULT
#define MALLOC_CAP_DEFAULT 0
#endif

static inline void* heap_caps_malloc(size_t bytes, unsigned caps) {
    (void)caps;
    return malloc(bytes);
}

static inline void heap_caps_free(void* ptr) { free(ptr); }
