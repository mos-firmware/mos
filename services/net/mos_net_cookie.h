#pragma once
/* Session-only cookie jar for the Web fetch path (P2-11a). Pure C: no ESP-IDF,
 * no allocation, unit tested on the host. Not part of the public contract.
 *
 * The jar lives in RAM only and is cleared when Web exits. Cookies are scoped
 * by host/domain, path and Secure; expiry is kept in monotonic milliseconds
 * relative to the caller's clock, so a device without a wall clock still
 * honours Max-Age. An Expires= cookie is treated as a session cookie when
 * wall_now_s <= 0 (no reliable wall clock). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_NET_COOKIE_MAX 8
#define MOS_NET_COOKIE_NAME_MAX 64
#define MOS_NET_COOKIE_VALUE_MAX 256
#define MOS_NET_COOKIE_DOMAIN_MAX 128
#define MOS_NET_COOKIE_PATH_MAX 96
#define MOS_NET_COOKIE_STORE_MAX 2048 /* sum of name+value+domain+path bytes */
#define MOS_NET_COOKIE_HEADER_INPUT_MAX 1536 /* reject an oversized Set-Cookie */

typedef struct {
    char name[MOS_NET_COOKIE_NAME_MAX];
    char value[MOS_NET_COOKIE_VALUE_MAX];
    char domain[MOS_NET_COOKIE_DOMAIN_MAX];
    char path[MOS_NET_COOKIE_PATH_MAX];
    uint16_t name_len;
    uint16_t value_len;
    uint16_t domain_len;
    uint16_t path_len;
    uint64_t expires_ms; /* 0 = session cookie (no expiry until clear/reboot) */
    uint64_t created_seq;
    bool host_only;      /* no Domain attribute: exact host match only */
    bool secure;         /* sent only over https */
} mos_net_cookie_t;

typedef struct {
    mos_net_cookie_t items[MOS_NET_COOKIE_MAX];
    size_t count;
    uint64_t next_seq;
} mos_net_cookie_jar_t;

void mos_net_cookie_jar_clear(mos_net_cookie_jar_t* jar);

/* Adds/replaces a cookie from one Set-Cookie header value received from
 * `request_host` (bare IPv4/IPv6 or host name), `request_secure` and
 * `request_path` (may include a query string; it is ignored). `now_ms` is a
 * monotonic clock, `wall_now_s` Unix seconds (<= 0 when unknown).
 * Returns true when the header was well-formed and processed (stored,
 * replaced or an explicit deletion); false when dropped as invalid, oversized,
 * insecure or cross-domain. Expired cookies are dropped; Max-Age takes
 * precedence over Expires; Max-Age <= 0 deletes a matching cookie. */
bool mos_net_cookie_ingest(mos_net_cookie_jar_t* jar, const char* request_host,
                           bool request_secure, const char* request_path,
                           const char* set_cookie, uint64_t now_ms,
                           int64_t wall_now_s);

/* Builds the Cookie request-header value for a request, matching host, path
 * and Secure, dropping expired cookies. Longer paths come first. Never writes
 * a partial cookie: if one does not fit, it is skipped. Returns the length and
 * NUL-terminates (0 when nothing matches). `cap` includes the terminator. */
size_t mos_net_cookie_header(mos_net_cookie_jar_t* jar, const char* request_host,
                             bool request_secure, const char* request_path,
                             uint64_t now_ms, char* out, size_t cap);

/* Parses the common Set-Cookie Expires forms (IMF-fixdate, RFC 850-style with
 * dashes, asctime) to Unix seconds. Exposed for host tests. */
bool mos_net_cookie_parse_http_date(const char* text, int64_t* unix_seconds);

#ifdef __cplusplus
}
#endif
