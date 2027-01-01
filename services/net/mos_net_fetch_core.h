#pragma once
/* Pure Web-fetch engine (P2-11a): redirects, session cookies, caps,
 * cancellation and result classification, driven by an injectable single-hop
 * transport. No ESP-IDF, no allocation: host tests drive it with a fake
 * transport and fake clocks. The device wrapper (mos_net_web.c) plugs in
 * mos_net_http_request_ex(). Not part of the public contract. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mos_net.h"
#include "mos_net_cookie.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void* ctx;
    /* One GET hop: never follows redirects, exposes response headers through
     * the event callback and streams the body. Returns the same classified
     * mos_net_err_t as mos_net_http_request_ex(). */
    mos_net_err_t (*get)(void* ctx, const char* url, const char* headers_blob,
                         uint32_t timeout_ms, mos_net_http_cb_t cb, void* cb_ctx,
                         mos_net_http_result_t* out);
    /* Monotonic milliseconds (used for the total budget and cookie expiry). */
    uint64_t (*now_ms)(void* ctx);
    /* Unix seconds; NULL or <= 0 means no reliable wall clock (Expires= cookies
     * are then kept for the session). */
    int64_t (*wall_now_s)(void* ctx);
} mos_net_fetch_transport_t;

/* Runs one validated Web fetch. `cookies` is the caller's session jar and is
 * updated by every Set-Cookie header received. `out` may be NULL. */
mos_net_err_t mos_net_fetch_run(mos_net_cookie_jar_t* cookies,
                                const mos_net_fetch_transport_t* transport,
                                const char* url, uint32_t timeout_ms,
                                mos_net_fetch_cancel_t* cancel,
                                mos_net_fetch_data_cb_t cb, void* ctx,
                                mos_net_fetch_result_t* out);

#ifdef __cplusplus
}
#endif
