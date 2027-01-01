/* Host platform shim for the runtime tests (plain gcc, no ESP-IDF). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mos_rt.h"

static char s_sd_root[512] = "/tmp/mos-host-sd";

void mos_host_set_sd_root(const char* root) {
    snprintf(s_sd_root, sizeof(s_sd_root), "%s", root != NULL ? root : "/tmp/mos-host-sd");
}

void mos_rt_log(int level, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    fprintf(stderr, "[%s] ", level == 1 ? "E" : level == 2 ? "W" : "I");
    vfprintf(stderr, fmt, args);
    fputc('\n', stderr);
    va_end(args);
}

void* mos_rt_alloc(size_t bytes) {
    return calloc(1, bytes > 0 ? bytes : 1);
}

void* mos_rt_alloc_exec(size_t bytes) {
    void* ptr = NULL;
    size_t span = (bytes + 63u) & ~(size_t)63u;
    if (posix_memalign(&ptr, 64, span > 0 ? span : 64) != 0) {
        return NULL;
    }
    memset(ptr, 0, span);
    return ptr;
}

void mos_rt_free(void* ptr) {
    free(ptr);
}

void mos_rt_sync_exec(void* base, size_t bytes) {
    (void)base;
    (void)bytes;
}

const char* mos_rt_sd_root(void) {
    return s_sd_root;
}

const char* mos_rt_language(void) {
    return "en-US";
}

void mos_rt_display_size(int32_t* width, int32_t* height) {
    if (width != NULL) {
        *width = 684;
    }
    if (height != NULL) {
        *height = 1216;
    }
}
