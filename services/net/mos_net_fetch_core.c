/* Pure Web-fetch engine (P2-11a).
 *
 * Policy, in one place and host tested with a fake transport:
 * - GET only; URL and every redirect target are revalidated by mos_net_url_allowed()
 *   (https anywhere, plain http only to a private host) and resolved without
 *   userinfo/fragments;
 * - at most MOS_NET_FETCH_MAX_REDIRECTS redirects, loop detection (URL hash),
 *   missing Location is an HTTP error and a malformed Location is an IO error;
 * - cookies are session-only, updated from Set-Cookie on every response
 *   (including redirects) and sent only to matching host/path/secure contexts;
 * - only a final 2xx with text/html, application/xhtml+xml or text/plain is
 *   delivered; non-2xx bodies and unsupported/encoded bodies are not;
 * - at most MOS_NET_FETCH_MAX_RESPONSE body bytes are delivered; the cap sets
 *   truncated and MOS_NET_ERR_TOO_LARGE, never a silent success;
 * - the whole-fetch timeout budget and the cancel token stop between chunks
 *   and between redirect hops. */
#include <stdio.h>
#include <string.h>

#include "mos_net_fetch_core.h"
#include "mos_net_fetch_policy.h"
#include "mos_net_internal.h"

#define FETCH_HEADERS_MAX (MOS_NET_HEADER_VALUE_MAX - 16 + 384)
#define FETCH_COOKIE_HEADER_MAX (MOS_NET_HEADER_VALUE_MAX - 16)
#define FETCH_MAX_RESPONSE_HEADERS 128
#define FETCH_TIMEOUT_DEFAULT 30000u
#define FETCH_TIMEOUT_MIN 1000u
#define FETCH_TIMEOUT_MAX 120000u

static bool cancel_requested(const mos_net_fetch_cancel_t* cancel) {
    return cancel != NULL && __atomic_load_n(&cancel->cancelled, __ATOMIC_ACQUIRE) != 0;
}

void mos_net_fetch_cancel_init(mos_net_fetch_cancel_t* cancel) {
    if (cancel != NULL) {
        __atomic_store_n(&cancel->cancelled, 0, __ATOMIC_RELAXED);
    }
}

void mos_net_fetch_cancel(mos_net_fetch_cancel_t* cancel) {
    if (cancel != NULL) {
        __atomic_store_n(&cancel->cancelled, 1, __ATOMIC_RELEASE);
    }
}

static bool ci_equal(const char* text, const char* lower) {
    if (text == NULL) {
        return false;
    }
    for (size_t i = 0;; ++i) {
        char a = text[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (a != lower[i]) {
            return false;
        }
        if (lower[i] == '\0') {
            return true;
        }
    }
}

static uint64_t url_hash(const char* url) {
    uint64_t hash = 1469598103934665603ull;
    for (const unsigned char* p = (const unsigned char*)url; *p != '\0'; ++p) {
        hash ^= (uint64_t)*p;
        hash *= 1099511628211ull;
    }
    return hash;
}

static bool append_header(char* out, size_t cap, size_t* used, const char* line) {
    size_t len = strlen(line);
    if (*used + len + 1 > cap) {
        return false;
    }
    memcpy(out + *used, line, len);
    *used += len;
    out[*used] = '\0';
    return true;
}

/* Copies a response header value, trimmed of surrounding OWS, rejecting
 * controls and oversized values. */
static bool copy_header_value(const char* value, char* out, size_t cap) {
    if (value == NULL) {
        return false;
    }
    size_t len = 0;
    while (value[len] != '\0') {
        unsigned char c = (unsigned char)value[len];
        if (c < 0x20 && c != '\t') {
            return false;
        }
        if (c == 0x7F) {
            return false;
        }
        ++len;
    }
    size_t start = 0;
    while (start < len && (value[start] == ' ' || value[start] == '\t')) {
        ++start;
    }
    while (len > start && (value[len - 1] == ' ' || value[len - 1] == '\t')) {
        --len;
    }
    size_t trimmed = len - start;
    if (trimmed + 1 > cap) {
        return false;
    }
    memcpy(out, value + start, trimmed);
    out[trimmed] = '\0';
    return true;
}

typedef struct {
    mos_net_cookie_jar_t* cookies;
    const mos_net_fetch_transport_t* transport;
    mos_net_fetch_cancel_t* cancel;
    mos_net_fetch_data_cb_t data_cb;
    void* data_ctx;
    mos_net_fetch_result_t* res;
    mos_net_url_t cur; /* parsed current URL for cookie scope */
    uint64_t deadline_ms;
    char location[MOS_NET_FETCH_URL_MAX];
    char content_type[MOS_NET_FETCH_CONTENT_TYPE_MAX];
    bool has_location;
    bool location_invalid;
    bool has_content_type;
    bool content_type_invalid;
    bool encoding_ok;
    bool redirect;
    bool ok_response;
    bool deliver;
    bool saw_status;
    bool stop;
    bool truncated;
    mos_net_err_t stop_err;
    int status;
    int header_count;
    size_t rx;
} fetch_ctx_t;

static void handle_header(fetch_ctx_t* f, const char* name, const char* value) {
    if (name == NULL) {
        return;
    }
    if (value == NULL) {
        value = "";
    }
    if (ci_equal(name, "location")) {
        char tmp[MOS_NET_FETCH_URL_MAX];
        bool ok = copy_header_value(value, tmp, sizeof(tmp)) && tmp[0] != '\0';
        if (!f->has_location) {
            f->has_location = true;
            if (!ok) {
                f->location_invalid = true;
            } else {
                memcpy(f->location, tmp, strlen(tmp) + 1);
            }
        } else if (!ok || strcmp(tmp, f->location) != 0) {
            f->location_invalid = true;
        }
    } else if (ci_equal(name, "content-type")) {
        char tmp[MOS_NET_FETCH_CONTENT_TYPE_MAX];
        bool ok = copy_header_value(value, tmp, sizeof(tmp)) && tmp[0] != '\0';
        if (!f->has_content_type) {
            f->has_content_type = true;
            if (!ok) {
                f->content_type_invalid = true;
                f->content_type[0] = '\0';
            } else {
                memcpy(f->content_type, tmp, strlen(tmp) + 1);
            }
        } else if (!ok || strcmp(tmp, f->content_type) != 0) {
            f->content_type_invalid = true;
        }
    } else if (ci_equal(name, "content-encoding")) {
        char tmp[64];
        if (!copy_header_value(value, tmp, sizeof(tmp)) ||
            !mos_net_content_encoding_identity(tmp)) {
            f->encoding_ok = false;
        }
    } else if (ci_equal(name, "set-cookie")) {
        uint64_t now = f->transport->now_ms(f->transport->ctx);
        int64_t wall = f->transport->wall_now_s != NULL
                           ? f->transport->wall_now_s(f->transport->ctx)
                           : 0;
        /* Invalid/oversized cookies are dropped separately from the fetch. */
        (void)mos_net_cookie_ingest(f->cookies, f->cur.host, f->cur.https, f->cur.path,
                                    value, now, wall);
    }
}

static bool on_hop_event(const mos_net_http_chunk_t* chunk, void* ctx) {
    fetch_ctx_t* f = (fetch_ctx_t*)ctx;
    if (chunk == NULL) {
        return true;
    }
    if (f->stop) {
        return false;
    }
    if (cancel_requested(f->cancel)) {
        f->stop = true;
        f->stop_err = MOS_NET_ERR_CANCELLED;
        return false;
    }
    uint64_t now = f->transport->now_ms(f->transport->ctx);
    if (now > f->deadline_ms) {
        f->stop = true;
        f->stop_err = MOS_NET_ERR_TIMEOUT;
        return false;
    }
    switch (chunk->event) {
        case MOS_NET_HTTP_HEADER:
            if (++f->header_count > FETCH_MAX_RESPONSE_HEADERS) {
                f->stop = true;
                f->stop_err = MOS_NET_ERR_IO;
                return false;
            }
            handle_header(f, chunk->header_name, chunk->header_value);
            if (f->stop) {
                return false;
            }
            return true;
        case MOS_NET_HTTP_STATUS: {
            int status = chunk->status;
            f->status = status;
            f->saw_status = true;
            f->res->status = status;
            if (mos_net_redirect_status(status)) {
                f->redirect = true;
                f->stop = true;
                return false; /* do not read a redirect body */
            }
            if (f->has_content_type && !f->content_type_invalid) {
                memcpy(f->res->content_type, f->content_type, strlen(f->content_type) + 1);
                f->res->content = mos_net_content_type_classify(f->content_type);
            } else {
                f->res->content_type[0] = '\0';
                f->res->content = f->has_content_type ? MOS_NET_CONTENT_UNSUPPORTED
                                                      : MOS_NET_CONTENT_NONE;
            }
            if (status >= 200 && status <= 299) {
                if (status == 204 || status == 205) {
                    f->ok_response = true;
                    f->deliver = false;
                    return true;
                }
                if (!f->has_content_type || f->content_type_invalid ||
                    f->res->content == MOS_NET_CONTENT_UNSUPPORTED || !f->encoding_ok) {
                    f->stop = true;
                    f->stop_err = MOS_NET_ERR_UNSUPPORTED_CONTENT;
                    return false;
                }
                f->ok_response = true;
                f->deliver = true;
                return true;
            }
            f->stop = true;
            f->stop_err = mos_net_http_status_error(status);
            return false;
        }
        case MOS_NET_HTTP_DATA: {
            if (!f->ok_response) {
                f->stop = true;
                f->stop_err = MOS_NET_ERR_IO;
                return false;
            }
            if (!f->deliver || chunk->len == 0) {
                return true;
            }
            if (chunk->data == NULL) {
                f->stop = true;
                f->stop_err = MOS_NET_ERR_IO;
                return false;
            }
            size_t remaining = MOS_NET_FETCH_MAX_RESPONSE - f->rx;
            if (remaining == 0) {
                f->truncated = true;
                f->stop = true;
                f->stop_err = MOS_NET_ERR_TOO_LARGE;
                return false;
            }
            size_t take = chunk->len < remaining ? chunk->len : remaining;
            size_t total = f->rx + take;
            f->rx = total;
            if (f->data_cb != NULL && !f->data_cb(chunk->data, take, total, f->data_ctx)) {
                f->stop = true;
                f->stop_err = cancel_requested(f->cancel) ? MOS_NET_ERR_CANCELLED
                                                          : MOS_NET_ERR_ABORTED;
                return false;
            }
            if (take < chunk->len) {
                f->truncated = true;
                f->stop = true;
                f->stop_err = MOS_NET_ERR_TOO_LARGE;
                return false;
            }
            return true;
        }
        case MOS_NET_HTTP_END:
        default:
            return true;
    }
}

mos_net_err_t mos_net_fetch_run(mos_net_cookie_jar_t* cookies,
                                const mos_net_fetch_transport_t* transport,
                                const char* url, uint32_t timeout_ms,
                                mos_net_fetch_cancel_t* cancel,
                                mos_net_fetch_data_cb_t cb, void* ctx,
                                mos_net_fetch_result_t* out) {
    mos_net_fetch_result_t result;
    memset(&result, 0, sizeof(result));
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    char cur[MOS_NET_FETCH_URL_MAX];
    cur[0] = '\0';
    uint64_t start_ms = 0;
    uint64_t deadline_ms = 0;
    bool clock_started = false;
    mos_net_fetch_cancel_t* cancel_arg = cancel;
    fetch_ctx_t f;
    memset(&f, 0, sizeof(f));

    mos_net_err_t err = MOS_NET_OK;
    if (cookies == NULL || transport == NULL || transport->get == NULL ||
        transport->now_ms == NULL || url == NULL) {
        err = MOS_NET_ERR_ARG;
        goto finish;
    }
    /* Only an absolute http/https URL can start a fetch; the resolver
     * lowercases the scheme and strips any fragment. */
    mos_net_url_resolve_t rr = mos_net_url_resolve(NULL, url, cur, sizeof(cur));
    if (rr == MOS_NET_URL_RESOLVE_SCHEME) {
        err = MOS_NET_ERR_DENIED;
        goto finish;
    }
    if (rr != MOS_NET_URL_RESOLVE_OK) {
        err = MOS_NET_ERR_ARG;
        goto finish;
    }
    if (!mos_net_url_allowed(cur)) {
        err = MOS_NET_ERR_DENIED;
        goto finish;
    }
    if (timeout_ms == 0) {
        timeout_ms = FETCH_TIMEOUT_DEFAULT;
    }
    if (timeout_ms < FETCH_TIMEOUT_MIN) {
        timeout_ms = FETCH_TIMEOUT_MIN;
    }
    if (timeout_ms > FETCH_TIMEOUT_MAX) {
        timeout_ms = FETCH_TIMEOUT_MAX;
    }
    start_ms = transport->now_ms(transport->ctx);
    deadline_ms = start_ms + timeout_ms;
    clock_started = true;

    uint64_t visited[MOS_NET_FETCH_MAX_REDIRECTS + 1];
    size_t visited_count = 0;
    visited[visited_count++] = url_hash(cur);

    f.cookies = cookies;
    f.transport = transport;
    f.cancel = cancel_arg;
    f.data_cb = cb;
    f.data_ctx = ctx;
    f.res = &result;
    f.deadline_ms = deadline_ms;

    for (;;) {
        if (cancel_requested(cancel_arg)) {
            err = MOS_NET_ERR_CANCELLED;
            break;
        }
        if (!mos_net_url_parse(cur, &f.cur)) {
            err = MOS_NET_ERR_IO;
            break;
        }
        f.has_location = false;
        f.location_invalid = false;
        f.location[0] = '\0';
        f.has_content_type = false;
        f.content_type_invalid = false;
        f.content_type[0] = '\0';
        f.encoding_ok = true;
        f.redirect = false;
        f.ok_response = false;
        f.deliver = false;
        f.saw_status = false;
        f.stop = false;
        f.truncated = false;
        f.stop_err = MOS_NET_OK;
        f.status = 0;
        f.header_count = 0;

        uint64_t now = transport->now_ms(transport->ctx);
        if (now >= f.deadline_ms) {
            err = MOS_NET_ERR_TIMEOUT;
            break;
        }
        uint64_t remaining64 = f.deadline_ms - now;
        uint32_t remaining = remaining64 > FETCH_TIMEOUT_MAX
                                 ? FETCH_TIMEOUT_MAX
                                 : (uint32_t)remaining64;
        if (remaining < FETCH_TIMEOUT_MIN) {
            /* The device transport clamps a short timeout up to 1 s; the
             * budget is still rechecked before every hop and event. */
            remaining = FETCH_TIMEOUT_MIN;
        }

        char cookie_header[FETCH_COOKIE_HEADER_MAX];
        size_t cookie_len = mos_net_cookie_header(
            cookies, f.cur.host, f.cur.https, f.cur.path, now, cookie_header,
            sizeof(cookie_header));
        char headers[FETCH_HEADERS_MAX];
        size_t used = 0;
        headers[0] = '\0';
        bool headers_ok =
            append_header(headers, sizeof(headers), &used,
                          "User-Agent: Mozilla/5.0 (compatible; mOS Web/0.1)\r\n") &&
            append_header(headers, sizeof(headers), &used,
                          "Accept: text/html,application/xhtml+xml,text/plain;q=0.9,*/*;q=0.1\r\n") &&
            append_header(headers, sizeof(headers), &used,
                          "Accept-Encoding: identity\r\n");
        if (headers_ok && cookie_len > 0) {
            headers_ok = append_header(headers, sizeof(headers), &used, "Cookie: ") &&
                         append_header(headers, sizeof(headers), &used, cookie_header) &&
                         append_header(headers, sizeof(headers), &used, "\r\n");
        }
        if (!headers_ok) {
            err = MOS_NET_ERR_IO;
            break;
        }

        mos_net_http_result_t hop;
        memset(&hop, 0, sizeof(hop));
        mos_net_err_t hop_err = transport->get(transport->ctx, cur, headers, remaining,
                                               on_hop_event, &f, &hop);
        now = transport->now_ms(transport->ctx);
        if (cancel_requested(cancel_arg)) {
            err = MOS_NET_ERR_CANCELLED;
            break;
        }
        if (f.truncated || (hop_err == MOS_NET_ERR_TOO_LARGE && hop.truncated)) {
            result.truncated = true;
        }
        if (f.stop) {
            if (f.stop_err == MOS_NET_OK && f.redirect) {
                /* handled below */
            } else {
                err = f.stop_err != MOS_NET_OK ? f.stop_err : MOS_NET_ERR_IO;
                break;
            }
        } else if (hop_err != MOS_NET_OK) {
            err = hop_err;
            break;
        } else if (!f.saw_status) {
            err = MOS_NET_ERR_IO;
            break;
        } else if (!f.redirect && !f.ok_response) {
            err = MOS_NET_ERR_IO;
            break;
        }

        if (f.redirect) {
            if (result.redirects >= MOS_NET_FETCH_MAX_REDIRECTS) {
                err = MOS_NET_ERR_TOO_MANY_REDIRECTS;
                break;
            }
            if (!f.has_location) {
                err = MOS_NET_ERR_HTTP;
                break;
            }
            if (f.location_invalid) {
                err = MOS_NET_ERR_IO;
                break;
            }
            char next[MOS_NET_FETCH_URL_MAX];
            mos_net_url_resolve_t next_rr =
                mos_net_url_resolve(cur, f.location, next, sizeof(next));
            if (next_rr == MOS_NET_URL_RESOLVE_SCHEME) {
                err = MOS_NET_ERR_DENIED;
                break;
            }
            if (next_rr != MOS_NET_URL_RESOLVE_OK) {
                err = MOS_NET_ERR_IO;
                break;
            }
            if (!mos_net_url_allowed(next)) {
                err = MOS_NET_ERR_DENIED;
                break;
            }
            uint64_t next_hash = url_hash(next);
            bool seen = false;
            for (size_t i = 0; i < visited_count; ++i) {
                if (visited[i] == next_hash) {
                    seen = true;
                    break;
                }
            }
            if (seen) {
                err = MOS_NET_ERR_TOO_MANY_REDIRECTS;
                break;
            }
            now = transport->now_ms(transport->ctx);
            if (now >= f.deadline_ms) {
                err = MOS_NET_ERR_TIMEOUT;
                break;
            }
            if (visited_count < sizeof(visited) / sizeof(visited[0])) {
                visited[visited_count++] = next_hash;
            }
            memcpy(cur, next, strlen(next) + 1);
            ++result.redirects;
            continue;
        }

        if (now > f.deadline_ms) {
            err = MOS_NET_ERR_TIMEOUT;
            break;
        }
        err = MOS_NET_OK;
        break;
    }
    result.truncated = result.truncated || f.truncated;
    result.rx_bytes = f.rx;

finish:
    result.error = err;
    if (clock_started) {
        uint64_t now = transport->now_ms(transport->ctx);
        uint64_t elapsed = now >= start_ms ? now - start_ms : 0;
        result.elapsed_ms = elapsed > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)elapsed;
    }
    if (cur[0] != '\0') {
        memcpy(result.final_url, cur, strlen(cur) + 1);
    }
    if (out != NULL) {
        *out = result;
    }
    return err;
}

mos_net_err_t mos_net_fetch_resolve_link(const char* base_url, const char* link,
                                         char* out, size_t cap) {
    if (base_url == NULL || link == NULL || out == NULL || cap == 0) {
        return MOS_NET_ERR_ARG;
    }
    mos_net_url_resolve_t rr = mos_net_url_resolve(base_url, link, out, cap);
    if (rr == MOS_NET_URL_RESOLVE_SCHEME) {
        out[0] = '\0';
        return MOS_NET_ERR_DENIED;
    }
    if (rr != MOS_NET_URL_RESOLVE_OK) {
        out[0] = '\0';
        return MOS_NET_ERR_ARG;
    }
    if (!mos_net_url_allowed(out)) {
        out[0] = '\0';
        return MOS_NET_ERR_DENIED;
    }
    return MOS_NET_OK;
}
