/* Host stubs for the parts of mos_abi.c that talk to FreeRTOS, the HAL and
 * services. The file/path wrappers under test are the real implementation. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "mos_hal.h"
#include "mos_http.h"
#include "mos_secrets.h"
#include "mos_services.h"
#include "mos_time_snapshot.h"

static bool s_exit_latched;

/* ------------------------------------------------------------- FreeRTOS */

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    return (SemaphoreHandle_t)(uintptr_t)1;
}

SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void) {
    return (SemaphoreHandle_t)(uintptr_t)1;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void) {
    return (SemaphoreHandle_t)(uintptr_t)1;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t ticks) {
    (void)semaphore;
    (void)ticks;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore) {
    (void)semaphore;
    return pdTRUE;
}

BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t semaphore, TickType_t ticks) {
    (void)semaphore;
    (void)ticks;
    return pdTRUE;
}

BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t semaphore) {
    (void)semaphore;
    return pdTRUE;
}

void vSemaphoreDelete(SemaphoreHandle_t semaphore) {
    (void)semaphore;
}

/* No threads on the host: report failure so the ABI does not pretend a task
 * started. The task wrappers are not under test here. */
BaseType_t xTaskCreate(void (*fn)(void*), const char* name, configSTACK_DEPTH_TYPE depth,
                       void* arg, UBaseType_t priority, TaskHandle_t* out) {
    (void)fn;
    (void)name;
    (void)depth;
    (void)arg;
    (void)priority;
    (void)out;
    return pdFAIL;
}

void vTaskDelete(TaskHandle_t task) {
    (void)task;
}

void vTaskDelay(TickType_t ticks) {
    (void)ticks;
}

TickType_t xTaskGetTickCount(void) {
    return 0;
}

/* ---------------------------------------------------------------- HAL */

int mos_hal_battery_percent(void) {
    return 50;
}

/* ----------------------------------------------------------- services */

bool mos_svc_settings_get(const char* key, char* out, uint32_t max_bytes) {
    (void)key;
    (void)out;
    (void)max_bytes;
    return false;
}

bool mos_svc_settings_set(const char* key, const char* value) {
    (void)key;
    (void)value;
    return false;
}

static int64_t s_svc_time_epoch;
static mos_local_time_snapshot_t s_local_snapshot;

void mos_host_set_time_epoch(int64_t epoch) {
    s_svc_time_epoch = epoch;
}

void mos_host_set_local_snapshot(const mos_local_time_snapshot_t* snapshot) {
    if (snapshot != NULL) {
        s_local_snapshot = *snapshot;
    } else {
        memset(&s_local_snapshot, 0, sizeof(s_local_snapshot));
    }
}

int64_t mos_svc_time(void) {
    return s_svc_time_epoch;
}

mos_result_t mos_svc_time_snapshot(mos_local_time_snapshot_t* out, uint32_t out_size) {
    if (out == NULL || out_size < (uint32_t)sizeof(mos_local_time_snapshot_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_LOCAL_TIME_SNAPSHOT_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_local_time_snapshot_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    mos_local_time_snapshot_t snap = s_local_snapshot;
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_LOCAL_TIME_SNAPSHOT_VERSION;
    *out = snap;
    return MOS_OK;
}

void mos_svc_toast(const char* text) {
    (void)text;
}

void mos_svc_keep_awake(bool on) {
    (void)on;
}

/* ------------------------------------------------------------- secrets */

bool mos_secrets_set(const char* app_id, const char* key, const char* value) {
    (void)app_id;
    (void)key;
    (void)value;
    return false;
}

bool mos_secrets_get(const char* app_id, const char* key, char* out, uint32_t max_bytes) {
    (void)app_id;
    (void)key;
    (void)out;
    (void)max_bytes;
    return false;
}

bool mos_secrets_remove(const char* app_id, const char* key) {
    (void)app_id;
    (void)key;
    return false;
}

/* ---------------------------------------------------------------- http */

int32_t mos_http_execute(const char* method, const char* url, const char* headers,
                         const uint8_t* body, uint32_t body_len, uint32_t timeout_ms,
                         int32_t* status_out, void (*on_chunk)(void*, const uint8_t*,
                                                              uint32_t),
                         void* ctx) {
    (void)method;
    (void)url;
    (void)headers;
    (void)body;
    (void)body_len;
    (void)timeout_ms;
    (void)on_chunk;
    (void)ctx;
    if (status_out != NULL) {
        *status_out = 0;
    }
    return MOS_ERR_UNSUPPORTED;
}

/* ------------------------------------------------- compiler-rt helpers */

/* mos_abi.c advertises the target's libgcc helpers as app symbols. The host
 * linker has no libgcc versions, and the tests never call them, so provide
 * the exact signatures the symbol table references. */
uint64_t __udivdi3(uint64_t a, uint64_t b) { return b != 0 ? a / b : 0; }
uint64_t __umoddi3(uint64_t a, uint64_t b) { return b != 0 ? a % b : 0; }
int64_t __divdi3(int64_t a, int64_t b) { return b != 0 ? a / b : 0; }
int64_t __moddi3(int64_t a, int64_t b) { return b != 0 ? a % b : 0; }
int64_t __ashldi3(int64_t a, int b) { return a << b; }
int64_t __ashrdi3(int64_t a, int b) { return a >> b; }
uint64_t __lshrdi3(uint64_t a, int b) { return a >> b; }
double __adddf3(double a, double b) { return a + b; }
double __subdf3(double a, double b) { return a - b; }
double __muldf3(double a, double b) { return a * b; }
double __divdf3(double a, double b) { return a / b; }
double __floatsidf(int a) { return (double)a; }
double __floatunsidf(unsigned a) { return (double)a; }
int __fixdfsi(double a) { return (int)a; }
unsigned __fixunsdfsi(double a) { return (unsigned)a; }
int __eqdf2(double a, double b) { return a == b ? 0 : 1; }
int __nedf2(double a, double b) { return a != b ? 0 : 1; }
int __ltdf2(double a, double b) { return a < b ? 0 : 1; }
int __ledf2(double a, double b) { return a <= b ? 0 : 1; }
int __gtdf2(double a, double b) { return a > b ? 0 : 1; }
int __gedf2(double a, double b) { return a >= b ? 0 : 1; }
float __extendsfdf2(float a) { return a; }
float __truncdfsf2(double a) { return (float)a; }

/* ------------------------------------------------------------- runtime */

void mos_runtime_latch_exit(void) {
    s_exit_latched = true;
}

bool mos_host_exit_latched(void) {
    return s_exit_latched;
}

/* ------------------------------------------------------- browser fetch */

/* Fake browser fetch path: test_web_fetch_extra.inc drives it. */
int g_web_fetch_calls, g_web_cancel_calls, g_web_clear_calls;
const struct mos_api* g_web_reenter_api; /* when set, the fetch re-enters web_fetch */
int32_t g_web_reenter_rc;

int32_t mos_http_web_fetch(const char* url, uint32_t timeout_ms,
                              bool (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len),
                              void* ctx, mos_web_fetch_result_t* out) {
    (void)timeout_ms;
    ++g_web_fetch_calls;
    if (strstr(url, "fail") != NULL) {
        out->status = 404;
        snprintf(out->final_url, sizeof(out->final_url), "%s", url);
        snprintf(out->error, sizeof(out->error), "%s", "http-status");
        return MOS_ERR_IO;
    }
    static const char body[] = "<p>hi</p>";
    out->status = 200;
    out->content = MOS_WEB_CONTENT_HTML;
    out->redirects = strstr(url, "redirect") != NULL ? 2u : 0u;
    snprintf(out->final_url, sizeof(out->final_url), "%s",
             out->redirects ? "https://www.example.com/" : url);
    snprintf(out->content_type, sizeof(out->content_type), "%s", "text/html; charset=utf-8");
    if (g_web_reenter_api != NULL) {
        mos_web_fetch_result_t inner;
        memset(&inner, 0, sizeof(inner));
        inner.struct_size = sizeof(inner);
        inner.version = MOS_WEB_FETCH_VERSION;
        g_web_reenter_rc = g_web_reenter_api->web_fetch(NULL, "https://example.com/", 0, 0, NULL,
                                                        NULL, &inner, sizeof(inner));
    }
    if (on_chunk != NULL && !on_chunk(ctx, (const uint8_t*)body, sizeof(body) - 1)) {
        return MOS_ERR_BUSY;
    }
    out->rx_bytes = sizeof(body) - 1;
    return MOS_OK;
}

void mos_http_web_cancel(void) { ++g_web_cancel_calls; }

int32_t mos_http_web_resolve_link(const char* base_url, const char* link, char* out, uint32_t cap) {
    if (strncmp(link, "javascript:", 11) == 0) return MOS_ERR_DENIED;
    int n = snprintf(out, cap, "%s%s", base_url, link);
    return n < 0 || (uint32_t)n >= cap ? MOS_ERR_INVALID : MOS_OK;
}

void mos_http_web_clear_session(void) { ++g_web_clear_calls; }
