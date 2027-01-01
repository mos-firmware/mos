/* Thin adapter over the mOS network service (services/net).
 *
 * The transport (TLS with the CA bundle, URL policy, header sanitising,
 * streaming) belongs to mos_net_http_request_ex(); this file only maps the
 * result codes used by the ABI and redacts anything it logs. The net component
 * is pulled in by main's REQUIRES; the weak reference keeps the runtime
 * component buildable (and cycle-free: net PRIV_REQUIRES runtime for secrets).
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "mos_http.h"
#include "mos_net.h"
#include "mos_redact.h"
#include "mos_rt.h"

extern mos_net_err_t mos_net_http_request_ex(const char* method, const char* url,
                                             const char* headers_blob,
                                             const void* body, size_t body_len,
                                             uint32_t timeout_ms,
                                             mos_net_http_cb_t cb, void* ctx,
                                             mos_net_http_result_t* out)
    __attribute__((weak));
extern const char* mos_net_err_str(mos_net_err_t err) __attribute__((weak));

typedef struct {
    void (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len);
    void* ctx;
} chunk_adapter_t;

static bool forward_chunk(const mos_net_http_chunk_t* chunk, void* context) {
    chunk_adapter_t* adapter = (chunk_adapter_t*)context;
    if (chunk->event == MOS_NET_HTTP_DATA && adapter->on_chunk != NULL &&
        chunk->data != NULL && chunk->len > 0) {
        adapter->on_chunk(adapter->ctx, chunk->data, (uint32_t)chunk->len);
    }
    return true;
}

static int32_t map_error(mos_net_err_t error) {
    switch (error) {
    case MOS_NET_OK:
    case MOS_NET_ERR_HTTP: /* exchange completed; status is in the result */
    case MOS_NET_ERR_AUTH:
        return MOS_OK;
    case MOS_NET_ERR_ARG:
        return MOS_ERR_INVALID;
    case MOS_NET_ERR_NO_MEM:
        return MOS_ERR_NOMEM;
    case MOS_NET_ERR_TIMEOUT:
        return MOS_ERR_TIMEOUT;
    case MOS_NET_ERR_DENIED:
        return MOS_ERR_DENIED;
    case MOS_NET_ERR_ABORTED:
        return MOS_ERR_BUSY;
    default:
        return MOS_ERR_IO;
    }
}

int32_t mos_http_execute(const char* method, const char* url, const char* headers,
                         const uint8_t* body, uint32_t body_len, uint32_t timeout_ms,
                         int32_t* status_out,
                         void (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len),
                         void* ctx) {
    if (status_out != NULL) {
        *status_out = 0;
    }
    if (method == NULL || url == NULL) {
        return MOS_ERR_INVALID;
    }
    if (mos_net_http_request_ex == NULL) {
        RT_LOGE("operation=http stage=net result=not_linked");
        return MOS_ERR_UNSUPPORTED;
    }
    chunk_adapter_t adapter = {.on_chunk = on_chunk, .ctx = ctx};
    mos_net_http_result_t result;
    memset(&result, 0, sizeof(result));
    mos_net_err_t error = mos_net_http_request_ex(
        method, url, headers, body, body_len, timeout_ms > 0 ? timeout_ms : 30000,
        on_chunk != NULL ? forward_chunk : NULL, on_chunk != NULL ? &adapter : NULL,
        &result);
    if (status_out != NULL) {
        *status_out = result.status;
    }
    if (error == MOS_NET_OK) {
        return MOS_OK;
    }
    if (error == MOS_NET_ERR_HTTP || error == MOS_NET_ERR_AUTH) {
        /* The HTTP exchange itself worked; the caller inspects the status. */
        return MOS_OK;
    }
    char redacted[512];
    mos_redact_url(url, redacted, sizeof(redacted));
    RT_LOGE("operation=http stage=request result=%s status=%d url=%s",
            mos_net_err_str != NULL ? mos_net_err_str(error) : "net", result.status,
            redacted);
    return map_error(error);
}

/* ---------------------------------------------------------- browser fetch */

extern mos_net_err_t mos_net_fetch_get(const char* url, uint32_t timeout_ms,
                                       mos_net_fetch_cancel_t* cancel,
                                       mos_net_fetch_data_cb_t cb, void* ctx,
                                       mos_net_fetch_result_t* out) __attribute__((weak));
extern void mos_net_fetch_cancel_init(mos_net_fetch_cancel_t* cancel) __attribute__((weak));
extern void mos_net_fetch_cancel(mos_net_fetch_cancel_t* cancel) __attribute__((weak));
extern void mos_net_fetch_clear_cookies(void) __attribute__((weak));
extern mos_net_err_t mos_net_fetch_resolve_link(const char* base_url, const char* link,
                                                char* out, size_t cap) __attribute__((weak));

/* One app fetch at a time (mos_abi.c serializes), so one token. */
static mos_net_fetch_cancel_t s_web_cancel;

typedef struct {
    bool (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len);
    void* ctx;
} web_chunk_adapter_t;

static bool forward_web_chunk(const uint8_t* data, size_t len, size_t total, void* context) {
    (void)total;
    web_chunk_adapter_t* adapter = (web_chunk_adapter_t*)context;
    return adapter->on_chunk(adapter->ctx, data, (uint32_t)len);
}

static int32_t map_web_error(mos_net_err_t error) {
    switch (error) {
    case MOS_NET_OK:
    case MOS_NET_ERR_TOO_LARGE: /* a valid prefix was delivered; truncated says so */
        return MOS_OK;
    case MOS_NET_ERR_ARG:
        return MOS_ERR_INVALID;
    case MOS_NET_ERR_NO_MEM:
        return MOS_ERR_NOMEM;
    case MOS_NET_ERR_TIMEOUT:
        return MOS_ERR_TIMEOUT;
    case MOS_NET_ERR_DENIED:
        return MOS_ERR_DENIED;
    case MOS_NET_ERR_ABORTED:
    case MOS_NET_ERR_CANCELLED:
        return MOS_ERR_BUSY;
    default:
        return MOS_ERR_IO;
    }
}

void mos_http_web_cancel(void) {
    if (mos_net_fetch_cancel != NULL) {
        mos_net_fetch_cancel(&s_web_cancel);
    }
}

int32_t mos_http_web_fetch(const char* url, uint32_t timeout_ms,
                              bool (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len),
                              void* ctx, mos_web_fetch_result_t* out) {
    if (mos_net_fetch_get == NULL || mos_net_fetch_cancel_init == NULL) {
        RT_LOGE("operation=web_fetch stage=net result=not_linked");
        snprintf(out->error, sizeof(out->error), "%s", "not-linked");
        return MOS_ERR_UNSUPPORTED;
    }
    mos_net_fetch_cancel_init(&s_web_cancel);
    web_chunk_adapter_t adapter = {.on_chunk = on_chunk, .ctx = ctx};
    /* The net result is large (final URL + content type); keep it off the
     * caller's worker stack. Single fetch at a time, so one static copy. */
    static mos_net_fetch_result_t result;
    memset(&result, 0, sizeof(result));
    mos_net_err_t error = mos_net_fetch_get(url, timeout_ms, &s_web_cancel,
                                            on_chunk != NULL ? forward_web_chunk : NULL,
                                            on_chunk != NULL ? &adapter : NULL, &result);
    out->status = result.status;
    out->content = (uint32_t)result.content;
    out->rx_bytes = (uint32_t)result.rx_bytes;
    out->elapsed_ms = result.elapsed_ms > 0 ? (uint32_t)result.elapsed_ms : 0;
    out->redirects = result.redirects;
    out->truncated = result.truncated ? 1u : 0u;
    snprintf(out->final_url, sizeof(out->final_url), "%s", result.final_url);
    snprintf(out->content_type, sizeof(out->content_type), "%s", result.content_type);
    out->error[0] = '\0';
    if (error != MOS_NET_OK && error != MOS_NET_ERR_TOO_LARGE) {
        snprintf(out->error, sizeof(out->error), "%s",
                 mos_net_err_str != NULL ? mos_net_err_str(error) : "net");
        char redacted[512];
        mos_redact_url(url, redacted, sizeof(redacted));
        RT_LOGE("operation=web_fetch stage=request result=%s status=%d url=%s", out->error,
                result.status, redacted);
    }
    return map_web_error(error);
}

int32_t mos_http_web_resolve_link(const char* base_url, const char* link, char* out, uint32_t cap) {
    if (mos_net_fetch_resolve_link == NULL) {
        return MOS_ERR_UNSUPPORTED;
    }
    mos_net_err_t error = mos_net_fetch_resolve_link(base_url, link, out, cap);
    if (error == MOS_NET_OK) return MOS_OK;
    return error == MOS_NET_ERR_DENIED ? MOS_ERR_DENIED : MOS_ERR_INVALID;
}

void mos_http_web_clear_session(void) {
    if (mos_net_fetch_clear_cookies != NULL) {
        mos_net_fetch_clear_cookies();
    }
}
