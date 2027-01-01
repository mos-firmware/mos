# `services/net` — Wi-Fi station + HTTPS transport (W10)

The device's only network path. Optional at the product level: nothing here runs
until `mos_net_init()` is called, and no credential is ever compiled in.

| file | role |
|---|---|
| `include/mos_net.h` | public contract: init, Wi-Fi, HTTPS transport, status, redaction |
| `mos_net.c` | `mos_net_init()`, `mos_net_ready()`, error names |
| `mos_net_wifi.c` | station bring-up, reconnect with backoff, `WIFI_STORAGE_RAM`, status, scan |
| `mos_net_scan.c` | scan-list shaping: hidden SSIDs, one row per SSID, signal order (host-tested) |
| `mos_net_cell.c` | interface selection: persisted `net/mode`, Wi-Fi vs cellular default route, DNS re-point |
| `mos_net_http.c` | `esp_http_client` wrapper: CA bundle, streaming, classification |
| `mos_net_web.c` | Web fetch public API (P2-11a): device transport, clocks, session cookie jar, redacted logging |
| `mos_net_cookie.{h,c}` | Web fetch session-only cookie jar (pure, host-tested) |
| `mos_net_fetch_policy.{h,c}` | Web fetch URL resolution, Content-Type/encoding and status policy (pure, host-tested) |
| `mos_net_fetch_core.{h,c}` | Web fetch redirect/cap/cancel/timeout engine with an injectable transport (pure, host-tested) |
| `mos_net_probe.c` | cached reachability for the UI (`mos_net_status`, `mos_net_probe`) |
| `mos_net_creds.c` | Four Wi-Fi records in the core secret store, most recent first |
| `mos_net_redact.c` | URL/header redaction for logs |
| `mos_net_url.c` | header-blob + URL parsing, private-host policy |
| `host_test/` | host tests for the pure logic (`run.sh`) |

Everything that blocks runs on the caller's task. Call `mos_net_http_request()`
and `mos_net_probe()` from a worker task, never from the UI thread;
`mos_net_status()` is a cheap cached read.

## Integration

`os/main/CMakeLists.txt` must require the component, and `app_main` should
bring it up after the HAL:

```c
#include "mos_net.h"

mos_net_init();   /* NVS, event loop, Wi-Fi station (no join) */
mos_net_start();  /* applies net/mode: joins Wi-Fi and/or starts cellular */
```

Nothing connects by itself: a device with no stored credentials stays off the
air until the shell or a provisioning path calls `mos_net_wifi_connect(ssid,
password)`.

### Cellular as the second interface (W24)

The domestic 470 carries an NT26 4G modem (`services/cellular`). Both
interfaces can be up; `mos_net_start()` applies the persisted mode and
`mos_net_set_mode()` changes it:

```c
mos_net_init();
mos_cellular_init();   /* probe + worker; does not block boot */
mos_net_start();       /* auto | wifi | cellular from NVS "net"/"mode" */
```

* `auto` — Wi-Fi while it is connected, cellular when it is not.
* `wifi` — the modem is put in `CFUN=0` (data and registration off); Wi-Fi joins
  as usual.
* `cellular` — Wi-Fi is disconnected (credentials kept), cellular data carries
  traffic. Refused when the hardware probe says the unit is Wi-Fi only.

The switch is applied live (default netif moved, the target's DHCP DNS servers
re-applied, lwIP DNS cache cleared), but the vendor firmware asks for a restart
when the user changes it and Mos documents the same advice: open sockets and
cached clients do not migrate between interfaces. `mos_net_active_link()` tells
the UI which one is carrying traffic.

### Wi-Fi credentials

The driver keeps its configuration in RAM. After the station gets an IP address,
a worker saves the confirmed SSID and password under `core.net`. The most recent
network uses the original `wifi.ssid` and `wifi.password` keys. Suffixes `.1`
through `.3` hold older networks. An unchanged primary costs no writes.
A failed save sets `save_failed` in Wi-Fi status and leaves the connection up.

`mos_net_wifi_connect_stored()` starts with the most recent network. Missing APs
rotate to the back. Authentication failures leave the retry queue until the next
explicit join, without changing the store. Retries back off to 30 seconds and
park for five minutes after at least three misses and a full pass.
`mos_net_wifi_connect_saved()` targets a specific SSID. `mos_net_wifi_saved()`
returns names only. `mos_net_wifi_forget_saved()` removes one network and
`mos_net_wifi_forget()` clears the set.

### Scanning for nearby networks

`mos_net_wifi_scan()` performs one blocking sweep (1-3 s: the driver visits
every 2.4 GHz channel) and returns the list the shell's picker draws:

```c
mos_net_wifi_ap_t nets[8];
int n = mos_net_wifi_scan(nets, 8);   /* worker task, never the UI thread */
/* n > 0: nets[0..n-1] sorted by RSSI; n < 0: MOS_NET_ERR_STATE/IO/TIMEOUT */
```

Hidden networks are dropped and an SSID reported by several BSSIDs becomes one
entry (its strongest copy); `mos_net_scan.c` owns that shaping and is covered by
`host_test/`. A scan is refused with `MOS_NET_ERR_STATE` while an association is
in progress, so callers should retry rather than treat it as fatal. Scanning
while connected is allowed and costs a brief pause in traffic.

The list does not expose 5 GHz or the BSSID: the 470's radio is 2.4 GHz only and
the picker joins by SSID.

## HTTPS transport

```c
mos_net_err_t mos_net_http_request("POST", "https://opencode.example.com/session/abc/message",
                                   headers_from_secret_store, body, body_len,
                                   30000, on_chunk, ctx);
```

* TLS: ESP-IDF CA bundle attached, host name verified. There is no flag to skip
  it; a private CA would need its certificate added to the bundle.
* Plain `http://` is refused for anything but a private address (`127/8`,
  `10/8`, `172.16/12`, `192.168/16`, `169.254/16`, `::1`, `fc00::/7`,
  `localhost`, `*.localhost`) — `SECURITY.md` rule 2.
* Redirects are **not** followed, so a Cloudflare Access login redirect shows up
  as `MOS_NET_ERR_AUTH` instead of silently dropping the service token.
* Headers: a blob of `Name: value` lines (CRLF or LF), at most 16, value up to
  1024 bytes. `Host`, `Content-Length`, `Connection` and `Transfer-Encoding` are
  refused (the client owns them).
* Request body: sent from the caller's buffer in 2 KB writes; cap
  `MOS_NET_HTTP_MAX_BODY` (256 KB).
* Response: streamed to the callback as `MOS_NET_HTTP_HEADER` then
  `MOS_NET_HTTP_STATUS` then `MOS_NET_HTTP_DATA`… then `MOS_NET_HTTP_END`.
  Returning `false` stops the transfer. Hard cap
  `MOS_NET_HTTP_MAX_RESPONSE` (1 MB).
* Errors: `NO_WIFI`, `DNS`, `CONNECT`, `TLS`, `TIMEOUT`, `AUTH` (401/403 or a
  Cloudflare Access login redirect), `HTTP` (other non-2xx), `TOO_LARGE`,
  `ABORTED`. Connect failures are split by a one-shot diagnosis (name lookup,
  then a 3 s TCP connect) so the UI can say "no route" or "certificate" rather
  than "network error".
* Logs contain method, redacted URL, status, byte count and time only. Header
  values and bodies are never logged; use `mos_net_redact_headers()` if an app
  wants to log its own. `mos_net_init()` pins the `esp_http_client` log tag at
  INFO because that component prints every request header at DEBUG (which would
  include `CF-Access-Client-Secret`); raise it again only with a throwaway token.

## Web fetch (P2-11a)

The built-in Web browser needs bounded redirects, response headers and
session cookies; the app transport above never follows redirects and exposes
no headers/cookies, so Web has its own native path. The app contract is
unchanged. Full policy, error model, cookie lifecycle, P2-11b/11c integration
notes and the device test plan are in `docs/WEB-FETCH.md`.

```c
mos_net_fetch_cancel_t cancel;
mos_net_fetch_cancel_init(&cancel);
mos_net_fetch_result_t res;
mos_net_err_t err = mos_net_fetch_get("https://example.com/page", 30000, &cancel,
                                      on_body, ctx, &res);
/* worker task only; res.status/final_url/content_type/truncated/redirects;
   res.error == err; on_body gets only the final 2xx text/html, xhtml or
   text/plain body, at most 1 MB (TOO_LARGE + truncated = valid prefix).
   Cancel from another task with mos_net_fetch_cancel(&cancel).
   Resolve tapped links with mos_net_fetch_resolve_link(current, href, out, cap).
   Call mos_net_fetch_clear_cookies() on Web exit (no fetch running). */
```

* URL/TLS: absolute http/https only; userinfo, controls, spaces and over-long
  URLs refused; fragments stripped. Plain HTTP only to a private host
  (`mos_net_url_allowed`); public HTTPS → HTTP redirects are `DENIED`. Every
  hop uses `mos_net_http_request_ex` (CA bundle, hostname check, no opt-out).
* Redirects: 301/302/303/307/308 as GET, default max 5, visit-hash loop
  detection; missing Location is `HTTP`, malformed/duplicate Location is `IO`,
  disallowed target is `DENIED`. Bodies of redirects/non-2xx are not delivered.
* Content: only `text/html`, `application/xhtml+xml`, `text/plain`;
  missing/other/malformed Content-Type or non-`identity` Content-Encoding is
  `UNSUPPORTED_CONTENT`; 204/205 is an empty success. Fixed browser headers
  (`User-Agent`, `Accept`, `Accept-Encoding: identity`) plus the session
  `Cookie` header; 128 response headers per hop.
* Limits: 1 MB body cap (`MOS_NET_FETCH_MAX_RESPONSE`), whole-fetch timeout
  (default 30 s, 1000..120000 ms), cancel token, `ABORTED` on a false data
  callback. New errors: `TOO_MANY_REDIRECTS`, `UNSUPPORTED_CONTENT`,
  `CANCELLED`; existing DNS/connect/TLS/timeout/HTTP/AUTH/TOO_LARGE/IO/NO_WIFI
  classifications are reused.
* Cookies: session-only static RAM jar cleared by
  `mos_net_fetch_clear_cookies()`; at most 8 cookies / 2048 bytes total, bounded
  name/value/domain/path and 1536-byte Set-Cookie input; host/domain, path and
  Secure matching; Max-Age/Expires (wall clock unknown → session); oldest
  eviction; invalid/oversized/control cookies dropped, never logged.
* Host tests: `host_test/run.sh` also builds `test_web_fetch.c` with a fake
  transport and fake clocks (URL resolution, redirects/loops/cap/downgrade,
  malformed headers, cookie scoping/expiry/eviction/clear, content/status
  mapping, cap/truncation, timeout/cancel, transport errors). No real network.
  The engine uses ~6-9 KB of caller stack plus the ~4.5 KB static jar; give
  the Web worker at least 16 KB stack.

## Memory

Per request (heap, released before the call returns): 1 KB receive buffer,
1.25 KB transmit buffer, plus mbedTLS handshake state (~20-30 KB, the same
allocation the runtime's HTTP client already needs). No request buffer is
shared or retained; request bodies are not copied.

## Not implemented (deliberate, phase 1)

Captive-portal handling, WPA-Enterprise, IPv6-only networks, HTTP/2, keep-alive
across requests, certificate pinning (a private CA goes into the bundle
instead).

**VPN (proposed, not built):** a WireGuard tunnel would be a third route chosen in
`route_locked()` (`mos_net_cell.c`), with the profile's DNS replacing `apply_dns()`'s
underlay servers. There is no hook for it yet.
