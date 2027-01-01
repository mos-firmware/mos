# Web fetch — validated, bounded native fetch for the built-in browser (P2-11a)

_Status: implemented in `services/net` (native API); the HTML parser (P2-11b)
and the Web screens (P2-11c) are separate tasks and are not in this slice._

Web is a built-in core feature (`docs/WEB-PARSER.md`). The app-facing
`mos_net_http_request*()` transport deliberately does **not** follow redirects
and exposes no response headers or cookies to apps. Web needs redirects and
response headers, so it has its own native fetch path in `services/net`. The
app transport and ABI are unchanged: app requests still never follow a
redirect and still see no response headers/cookies.

Scope of v1 fetch: direct `GET` of a page URL only. No search engine, proxy,
account, login/form flow, POST, JavaScript, images/fonts/frames/subresources,
background fetching or tabs. No certificate bypass.

## Public API (`services/net/include/mos_net.h`)

```c
typedef enum {
    MOS_NET_CONTENT_NONE = 0,
    MOS_NET_CONTENT_HTML,        /* text/html */
    MOS_NET_CONTENT_XHTML,       /* application/xhtml+xml */
    MOS_NET_CONTENT_TEXT,        /* text/plain */
    MOS_NET_CONTENT_UNSUPPORTED,
} mos_net_content_t;

typedef struct {
    mos_net_err_t error;
    int status;                  /* final HTTP status, 0 = none */
    char final_url[MOS_NET_FETCH_URL_MAX];               /* last URL addressed */
    char content_type[MOS_NET_FETCH_CONTENT_TYPE_MAX];   /* raw final header */
    mos_net_content_t content;
    size_t rx_bytes;             /* body bytes delivered, <= cap */
    int32_t elapsed_ms;
    uint8_t redirects;           /* redirects followed */
    bool truncated;              /* cap hit: delivered bytes are a prefix */
} mos_net_fetch_result_t;

typedef bool (*mos_net_fetch_data_cb_t)(const uint8_t* data, size_t len,
                                        size_t total, void* ctx);

typedef struct { int cancelled; } mos_net_fetch_cancel_t;
void mos_net_fetch_cancel_init(mos_net_fetch_cancel_t* cancel);
void mos_net_fetch_cancel(mos_net_fetch_cancel_t* cancel);   /* any task */

mos_net_err_t mos_net_fetch_get(const char* url, uint32_t timeout_ms,
                                mos_net_fetch_cancel_t* cancel,
                                mos_net_fetch_data_cb_t cb, void* ctx,
                                mos_net_fetch_result_t* out);
void mos_net_fetch_clear_cookies(void);

mos_net_err_t mos_net_fetch_resolve_link(const char* base_url, const char* link,
                                         char* out, size_t cap);
```

- `mos_net_fetch_get()` is one validated, bounded, redirect-following `GET`.
  Call it from a worker task, never the GUI task. `cb` receives only the body
  of the final 2xx response whose Content-Type is supported. `cb` returning
  false stops the transfer (`MOS_NET_ERR_ABORTED`; `MOS_NET_ERR_CANCELLED` when
  the token was raised). `out` and `cancel` may be NULL; `cb` may be NULL.
- `mos_net_fetch_cancel()` may be called from another task while the fetch
  runs (atomic flag); the token must be initialized per fetch.
- `mos_net_fetch_resolve_link()` resolves an HTML link target against the
  current page URL with the same rules as redirects and returns a canonical
  absolute URL (fragment stripped). It returns `MOS_NET_ERR_DENIED` for
  non-http(s) schemes and for public plain-http targets, `MOS_NET_ERR_ARG` for
  malformed/over-long input. It fetches nothing.
- `mos_net_fetch_clear_cookies()` clears the session jar. Call it when Web
  exits, only while no fetch is active.
- `result.final_url` is the last URL addressed and `result.status` the final
  response status (both are set on failure too when known). `result.content`
  and `content_type` describe the final response; `content` is
  `UNSUPPORTED` when a Content-Type header was present but malformed,
  oversized or not one of the three supported types.

Memory/stack: the jar is ~4.5 KB of static BSS (not heap, not per request).
The engine keeps URL/parsed-URL/header/cookie buffers on the caller's stack
(roughly 6-9 KB worst case with the resolver); create the Web fetch worker
with at least 16 KB of stack. Each hop's TLS allocation is the existing
`mos_net_http_request_ex` cost and is released before the next hop.

## URL and TLS policy

- The initial URL must be absolute; a scheme is matched case-insensitively and
  normalized to lower case. Fragments are stripped and never sent.
- Syntax: userinfo (`user:pass@`) is always rejected, as are controls, spaces,
  other schemes and over-long results (URL cap 768 B, path+query cap 512 B from
  the existing parser). Rejection is `MOS_NET_ERR_ARG` for the initial URL and
  `MOS_NET_ERR_IO` for a malformed redirect Location.
- `mos_net_url_allowed()` applies unchanged: HTTPS anywhere; plain HTTP only to
  a private host (`127/8`, `10/8`, `172.16/12`, `192.168/16`, `169.254/16`,
  `::1`, `fc00::/7`, `localhost`, `*.localhost`). A public plain-HTTP target is
  `MOS_NET_ERR_DENIED`, including an HTTPS-to-HTTP redirect downgrade to a
  public host. HTTPS-to-HTTP to a private host remains allowed by that policy.
- TLS uses the existing `mos_net_http_request_ex()` path: ESP-IDF CA bundle
  attached, hostname verified, no opt-out. `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE`
  is required at compile time (`#error` otherwise). Every redirect hop goes
  through this same transport and policy, so TLS is revalidated per hop.

## Redirects and headers

- Only 301/302/303/307/308 are followed, always as `GET` (the fetch is GET
  only). At most `MOS_NET_FETCH_MAX_REDIRECTS` (default 5) redirects; a loop
  (repeat of an already visited URL hash) or exceeding the cap is
  `MOS_NET_ERR_TOO_MANY_REDIRECTS`.
- `Location` is resolved against the current URL (absolute, protocol-relative,
  root-relative, relative path, query-only; fragment stripped). A missing
  `Location` on a redirect status is reported as `MOS_NET_ERR_HTTP` with the
  3xx status; an empty, control-bearing, over-long or inconsistent duplicate
  `Location` is `MOS_NET_ERR_IO`; a disallowed target is `MOS_NET_ERR_DENIED`.
- Redirect bodies are never delivered. `result.redirects` reports hops
  followed; `result.final_url` is the final URL.
- Request headers are fixed and bounded: `User-Agent: Mozilla/5.0 (compatible;
  mOS Web/0.1)`, an `Accept` list for the three supported text types, and
  `Accept-Encoding: identity` (compressed bodies are not decoded). The only
  variable request header is the session `Cookie` header. No caller headers,
  Authorization, or URL credentials are sent.
- Response headers are bounded (at most 128 per hop; recognized values are
  length- and control-checked). A transport that ends a hop without a status
  is a protocol error (`MOS_NET_ERR_IO`). Logs contain only redacted URLs,
  method, status, content classification, byte/redirect counts and time;
  header values, cookies and bodies are never logged.

## Content-Type and body policy

- Supported: `text/html`, `application/xhtml+xml`, `text/plain`
  (case-insensitive media type; parameters such as charset are ignored for
  classification and the raw final header is exposed in `content_type`).
- A 2xx response with a missing, empty, malformed, oversized or other
  Content-Type is `MOS_NET_ERR_UNSUPPORTED_CONTENT`; its body is not delivered.
  `result.content_type` still holds the trimmed raw value when it fit.
- `Content-Encoding` must be absent/empty or `identity`; `gzip`/`deflate`/etc.
  is `MOS_NET_ERR_UNSUPPORTED_CONTENT` rather than feeding binary bytes to the
  parser. The fetch asks for identity, but a server that ignores that is
  reported honestly.
- 204/205 No Content is a legitimate empty success (no Content-Type needed).
- A 2xx with a supported type and an empty body is a success; deciding that
  there is no readable text belongs to P2-11b/P2-11c.
- Final non-2xx: 401/403 is `MOS_NET_ERR_AUTH`; every other status is
  `MOS_NET_ERR_HTTP`; bodies are never delivered. A redirect to a login page
  is followed like any other redirect (the browser has no persistent login);
  the final page or a final 401/403 is reported honestly.
- No partial/empty data is reported as success: a transport error after some
  body bytes returns that error with the bytes already delivered counted in
  `rx_bytes`.

## Limits, truncation, timeout and cancellation

- Body cap: `MOS_NET_FETCH_MAX_RESPONSE` = `MOS_NET_HTTP_MAX_RESPONSE`
  (1 MB, compile-time overridable). At most that many body bytes are delivered
  to `cb`. When more bytes arrive the fetch stops, sets `truncated = true` and
  returns `MOS_NET_ERR_TOO_LARGE`; the delivered bytes are a valid response
  prefix. A response of exactly the cap is a normal success with
  `truncated = false`. The device transport has the same 1 MB cap and may hit
  it first; the same `truncated` / `MOS_NET_ERR_TOO_LARGE` result is surfaced.
  No buffer accumulates the body in the engine.
- Timeout: `timeout_ms` is the whole-fetch budget (0 = 30000, clamped
  1000..120000). It is checked before every hop, during header/status/data
  events and between redirects; the remaining budget is passed as the
  per-hop timeout (the device transport clamps a short hop to 1 s, and the
  engine rechecks the absolute deadline). Exceeding it returns
  `MOS_NET_ERR_TIMEOUT`; a response that finishes after the budget is not
  reported as success.
- Cancellation: the cancel token is checked before the first hop, on every
  event and between hops; it returns `MOS_NET_ERR_CANCELLED`. Data already
  passed to `cb` stays delivered. `cb` returning false returns
  `MOS_NET_ERR_ABORTED` (or `CANCELLED` if the token is also set).

## Error model

| error | Web fetch meaning |
|---|---|
| `MOS_NET_OK` | final 2xx with supported Content-Type (or 204/205); body complete within cap |
| `MOS_NET_ERR_ARG` | NULL/invalid arguments, malformed initial URL, or over-long URL |
| `MOS_NET_ERR_STATE` | `mos_net_init()` not done / no service state |
| `MOS_NET_ERR_NO_MEM` | transport allocation failure |
| `MOS_NET_ERR_NO_WIFI` | no active Wi-Fi/link |
| `MOS_NET_ERR_DNS` | name lookup failed |
| `MOS_NET_ERR_CONNECT` | refused/no route/reachable transport failed |
| `MOS_NET_ERR_TLS` | certificate/handshake failure, never bypassed |
| `MOS_NET_ERR_TIMEOUT` | whole-fetch budget or transport timeout |
| `MOS_NET_ERR_HTTP` | final non-2xx status (or redirect with no Location) |
| `MOS_NET_ERR_AUTH` | final 401/403 |
| `MOS_NET_ERR_TOO_LARGE` | body cap reached; see `truncated` |
| `MOS_NET_ERR_TOO_MANY_REDIRECTS` | redirect cap reached or loop detected |
| `MOS_NET_ERR_UNSUPPORTED_CONTENT` | missing/other/malformed Content-Type, or non-identity Content-Encoding |
| `MOS_NET_ERR_ABORTED` | data callback returned false |
| `MOS_NET_ERR_CANCELLED` | cancel token raised |
| `MOS_NET_ERR_DENIED` | URL policy: public plain HTTP, HTTPS-to-public-HTTP redirect, other scheme |
| `MOS_NET_ERR_IO` | EOF without status, malformed redirect/headers, transport I/O |
| `NO_MEM`/`STATE`/etc. | propagated from the existing transport |

`mos_net_err_str()` names all values (log-safe, no secrets).

## Session cookie jar

The jar lives in the net component (static RAM), is updated from every
`Set-Cookie` response header including redirect responses, and is sent only
in matching request contexts. It is cleared on Web exit by
`mos_net_fetch_clear_cookies()`; nothing is written to NVS or SD and cookies
do not survive a reboot or Web exit. P2-11c owns calling the clear on exit.

Limits (all fixed, no heap): 8 cookies; 2048 bytes total across
name+value+domain+path; name <= 63 B; value <= 255 B; domain <= 127 B;
path <= 95 B; a single `Set-Cookie` header <= 1536 B. Outbound `Cookie`
header values are capped at 1007 chars so the line fits the existing
1024-byte transport header-line/value limit. A new cookie that would exceed
the count or byte cap evicts the oldest stored cookie; a single oversized
cookie is rejected. The outgoing header never splits a cookie; one that does
not fit is omitted.

Parsing/matching:

- `name=value` with a token name and a control-free value; `;`-separated
  attributes. `Domain` (leading dot stripped) must domain-match the request
  host, must not be used on an IP host, and must have a dot (so single-label
  domains/public-suffix-style `Domain=com` are rejected). Without `Domain` the
  cookie is host-only (exact host only); with it, subdomains match on a label
  boundary (`notexample.com` and `example.com.evil.com` do not match
  `example.com`). Ports are ignored as in RFC 6265.
- `Path` must start with `/`; otherwise the default path is the request
  path's directory. Matching is a path-prefix on a `/` boundary.
- `Secure` is stored only from an HTTPS response and sent only over HTTPS.
- `Max-Age` (relative to the monotonic clock) takes precedence over
  `Expires`; `Max-Age <= 0` deletes the matching cookie. `Expires` accepts the
  common IMF-fixdate, RFC 850-style with dashes and asctime forms; when the
  device wall clock is not set (`time()` <= 2001) an `Expires` cookie is kept
  for the session instead of expiring instantly. Expired cookies are dropped
  at send/header time.
- `HttpOnly` and `SameSite` are accepted and ignored (there is no script
  context); unknown attributes are ignored. `__Secure-` requires `Secure`;
  `__Host-` requires HTTPS, `Secure`, no `Domain` and `Path=/`.
- Cross-domain, insecure-`Secure`, control-bearing, malformed or oversized
  cookies are dropped individually without failing the fetch. A replaced
  cookie (same name/domain/path) takes the new attributes and expiry.

## P2-11b / P2-11c integration notes

- P2-11b (parser) is not implemented here. It should consume the bytes passed
  to `cb` (or the stored prefix up to 1 MB) and preserve link `href` targets.
  It gets `result.content` and raw `content_type`; the fetch does not decode
  charsets or compression and rejects non-identity encodings. Do not fetch
  images/fonts/frames/trackers.
- P2-11c (Web screens): run `mos_net_fetch_get()` on a worker task with a
  cancel token; `mos_net_fetch_cancel()` on Cancel/exit and call
  `mos_net_fetch_clear_cookies()` after the worker has stopped on Web exit.
  Serialize fetches; the jar is not locked against a concurrent fetch.
  Resolve tapped links with `mos_net_fetch_resolve_link(current_url, href,
  ...)` and open only `MOS_NET_OK` results; ignore/disable other schemes.
- Result handling: `MOS_NET_OK` → parse the delivered body; `TOO_LARGE` with
  `truncated == true` → parse the delivered prefix and show a truncation
  notice; `UNSUPPORTED_CONTENT` → show the unsupported-content reason with
  `content_type`; `AUTH`/`HTTP` → show the status honestly; `TIMEOUT`,
  `CANCELLED`, `ABORTED`, TLS/DNS/connect/no-Wi-Fi → the existing error/retry
  states. Empty data with a supported type is "no readable text" in 11b/11c,
  not here. Do not log URLs, headers or cookies without redaction; use
  `mos_net_redact_url()` for any URL log.
- Keep the app `http_request*` path unchanged: it still never follows
  redirects (a Cloudflare Access login redirect is `MOS_NET_ERR_AUTH`) and
  still exposes no response headers or cookies. Do not route app requests
  through the Web fetch path.

## Host tests and validation

Pure modules (no ESP-IDF, no allocation) live in `services/net`:

- `mos_net_cookie.{h,c}` — session cookie parse/match/expiry/bounds/clear;
- `mos_net_fetch_policy.{h,c}` — URL resolution, Content-Type/encoding and
  status classification;
- `mos_net_fetch_core.{h,c}` — redirect/cap/cancel/timeout engine with an
  injectable single-hop transport and clocks.

`bash services/net/host_test/run.sh` runs the existing net suite plus
`host_test/test_web_fetch.c` with a fake transport: URL resolution chains,
redirects/loops/cap/downgrade, malformed/duplicate/oversized headers, cookie
domain/path/secure/expiry/eviction/clear, content types/encodings, 401/403/
4xx/5xx/204, size-cap/truncation (exact cap and over), timeout budgets,
cancellation and callback abort, TLS/DNS/connect/no-Wi-Fi propagation, and
unchanged URL policy. The app `http_request` implementation is untouched;
its existing non-following contract is preserved.

## Device test plan (not done yet)

1. Flash a build containing this component and the later Web worker; boot to
   `shell ready`, no panic. (Emulator boot checks init/layout only; it does not
   exercise the radio.)
2. Real HTTPS with a valid certificate through the CA bundle succeeds; a bad
   certificate/hostname returns `MOS_NET_ERR_TLS` with no bypass and no content.
3. Redirects on device: relative and cross-host Location, 301/302/303/307/308,
   loop and >5 hop cap (`TOO_MANY_REDIRECTS`), public HTTPS→HTTP downgrade
   (`DENIED`), private HTTP allowed; confirm each hop's certificate is checked.
4. Session cookies: Set-Cookie on a redirect is sent to the same host/path,
   not across hosts; Secure not sent over HTTP; expiry/delete works; clear on
   Web exit (`mos_net_fetch_clear_cookies`) leaves no cookie on a later fetch.
5. 1 MB cap: a larger page delivers a truncated prefix with
   `TOO_LARGE`/`truncated`; exact cap is success; heap before/after is stable;
   cancel mid-download stops promptly; timeout budget ends the fetch.
6. Content-Type: HTML, XHTML and plain text are delivered; JSON/binary/
   missing/oversized types and `gzip`/`deflate` bodies report
   `UNSUPPORTED_CONTENT` with no bytes delivered.
7. Logs: `idf.py monitor` shows no cookie, query secret or header value while
   a redirect/cookie fetch runs; `esp_http_client` stays at INFO.
8. Measure stack high-water on the Web worker (>=16 KB requested) and heap
   around fetches; confirm no persistent storage of cookies or pages.
