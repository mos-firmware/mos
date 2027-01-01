#pragma once
/* Pure Web-fetch policy helpers (P2-11a): URL resolution, Content-Type
 * classification and status mapping. No ESP-IDF, host-tested. */
#include <stdbool.h>
#include <stddef.h>

#include "mos_net.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MOS_NET_URL_RESOLVE_OK = 0,
    MOS_NET_URL_RESOLVE_BAD,    /* malformed, userinfo, too long, bad base */
    MOS_NET_URL_RESOLVE_SCHEME, /* absolute URL with a scheme other than http/https */
} mos_net_url_resolve_t;

/* Resolves `ref` (absolute http/https URL, protocol-relative, root-relative,
 * relative path or query, with an optional fragment that is stripped) against
 * `base` (an absolute canonical URL; may be NULL only for an absolute ref) and
 * writes a canonical absolute URL without fragment to `out`. Rejects controls,
 * spaces, userinfo, other schemes and over-long results. This resolver checks
 * syntax only; the caller applies mos_net_url_allowed() to the result. */
mos_net_url_resolve_t mos_net_url_resolve(const char* base, const char* ref, char* out,
                                          size_t cap);

/* Classifies a Content-Type header value: text/html, application/xhtml+xml or
 * text/plain (parameters ignored, case-insensitive). A missing/empty value is
 * NONE; another media type, malformed or oversized value is UNSUPPORTED. */
mos_net_content_t mos_net_content_type_classify(const char* value);
const char* mos_net_content_str(mos_net_content_t content);

/* True when a Content-Encoding value is absent/empty or "identity" only. The
 * fetch requests Accept-Encoding: identity and treats any other coding as
 * unsupported content rather than handing compressed bytes to the parser. */
bool mos_net_content_encoding_identity(const char* value);

/* 301/302/303/307/308 are followable for GET (the fetch is GET-only). */
bool mos_net_redirect_status(int status);

/* Final status classification for the browser: 2xx OK, 401/403 AUTH, other
 * non-2xx HTTP. Redirect statuses are handled before this is consulted. */
mos_net_err_t mos_net_http_status_error(int status);

#ifdef __cplusplus
}
#endif
