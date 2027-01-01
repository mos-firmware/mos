/* Device wrapper for the Web fetch path (P2-11a).
 *
 * The redirect/cookie/cap policy lives in the pure fetch_core/policy/cookie
 * modules (host tested). This file only plugs in the existing validated
 * mos_net_http_request_ex() transport (CA bundle, host name verification, no
 * redirect following inside one hop) and the device clocks, and owns the
 * single session-only cookie jar. */
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "mos_net.h"
#include "mos_net_cookie.h"
#include "mos_net_fetch_core.h"
#include "mos_net_fetch_policy.h"

static const char* TAG = "mos.net";

/* One Web session at a time: the caller (P2-11c) runs fetches on a worker task
 * and clears the jar only when no fetch is in flight. */
static mos_net_cookie_jar_t s_cookies;

static mos_net_err_t web_hop(void* ctx, const char* url, const char* headers_blob,
                             uint32_t timeout_ms, mos_net_http_cb_t cb, void* cb_ctx,
                             mos_net_http_result_t* out) {
    (void)ctx;
    /* One hop only: mos_net_http_request_ex() keeps disable_auto_redirect and
     * validates TLS/CA/hostname; the pure engine owns redirect policy. */
    return mos_net_http_request_ex("GET", url, headers_blob, NULL, 0, timeout_ms, cb,
                                   cb_ctx, out);
}

static uint64_t web_now_ms(void* ctx) {
    (void)ctx;
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static int64_t web_wall_now_s(void* ctx) {
    (void)ctx;
    time_t now = time(NULL);
    /* Before the RTC is set the epoch is near zero; treat as unknown so an
     * Expires= cookie is kept for this session instead of expiring instantly. */
    return now > 1000000000 ? (int64_t)now : 0;
}

mos_net_err_t mos_net_fetch_get(const char* url, uint32_t timeout_ms,
                                mos_net_fetch_cancel_t* cancel,
                                mos_net_fetch_data_cb_t cb, void* ctx,
                                mos_net_fetch_result_t* out) {
    mos_net_fetch_transport_t transport;
    memset(&transport, 0, sizeof(transport));
    transport.get = web_hop;
    transport.now_ms = web_now_ms;
    transport.wall_now_s = web_wall_now_s;

    mos_net_fetch_result_t local;
    mos_net_fetch_result_t* result = out != NULL ? out : &local;
    mos_net_err_t err = mos_net_fetch_run(&s_cookies, &transport, url, timeout_ms, cancel,
                                          cb, ctx, result);
    /* Log only redacted URLs, status, classification, counts and time. Header
     * values, cookies, bodies and query secrets never reach the log. */
    char first[192];
    char last[192];
    mos_net_redact_url(url, first, sizeof(first));
    mos_net_redact_url(result->final_url, last, sizeof(last));
    if (err == MOS_NET_OK) {
        ESP_LOGD(TAG, "fetch: GET %s -> %s [%d %s, %u bytes, %u redirects, %ld ms]", first,
                 last, result->status, mos_net_content_str(result->content),
                 (unsigned)result->rx_bytes, (unsigned)result->redirects,
                 (long)result->elapsed_ms);
    } else {
        ESP_LOGW(TAG, "fetch: GET %s -> %s -> %s (status %d, %u bytes, %u redirects, %ld ms)",
                 first, last, mos_net_err_str(err), result->status,
                 (unsigned)result->rx_bytes, (unsigned)result->redirects,
                 (long)result->elapsed_ms);
    }
    return err;
}

void mos_net_fetch_clear_cookies(void) { mos_net_cookie_jar_clear(&s_cookies); }
