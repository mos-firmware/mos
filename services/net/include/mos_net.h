#pragma once
/* Mos network service: Wi-Fi station + HTTPS transport.
 *
 * Optional and runtime-configured. Nothing here reads a credential from
 * sdkconfig or from a committed file: Wi-Fi credentials go through the core
 * secret store (NVS), and the OpenCode app's Cloudflare Access token lives in
 * the same store and is passed to the transport as request headers.
 *
 * Threading: mos_net_http_request() and mos_net_probe() block for up to
 * timeout_ms and drive TLS; call them from a worker task, never from the UI
 * thread. mos_net_status() only reads cached state and is cheap. Each request
 * builds and frees its own small client, so two tasks may make requests at the
 * same time; there is no shared request buffer.
 *
 * Memory: one request costs ~2.5 KB of heap (1 KB rx buffer, 1.2 KB tx
 * buffer) plus mbedTLS handshake state, all released before the call returns.
 * Bodies are streamed to the callback; nothing is accumulated here.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Errors                                                                    */
/* ------------------------------------------------------------------------- */

typedef enum {
    MOS_NET_OK = 0,
    MOS_NET_ERR_ARG = -1,       /* bad argument, malformed URL/header blob */
    MOS_NET_ERR_STATE = -2,     /* service not initialised, or no credentials */
    MOS_NET_ERR_NO_MEM = -3,
    MOS_NET_ERR_NO_WIFI = -4,   /* station is not connected */
    MOS_NET_ERR_DNS = -5,       /* host name did not resolve */
    MOS_NET_ERR_CONNECT = -6,   /* no route, refused, unreachable */
    MOS_NET_ERR_TLS = -7,       /* handshake or certificate validation failed */
    MOS_NET_ERR_TIMEOUT = -8,
    MOS_NET_ERR_HTTP = -9,      /* reachable, status outside 2xx (see status) */
    MOS_NET_ERR_AUTH = -10,     /* 401/403, or a Cloudflare Access login redirect */
    MOS_NET_ERR_TOO_LARGE = -11,
    MOS_NET_ERR_ABORTED = -12,  /* the response callback asked to stop */
    MOS_NET_ERR_IO = -13,
    MOS_NET_ERR_DENIED = -14,   /* refused by policy (plain HTTP to a public host) */
    MOS_NET_ERR_TOO_MANY_REDIRECTS = -15, /* Web fetch: redirect cap or loop */
    MOS_NET_ERR_UNSUPPORTED_CONTENT = -16, /* Web fetch: not html/xhtml/plain, or encoded */
    MOS_NET_ERR_CANCELLED = -17, /* Web fetch: caller raised the cancel token */
} mos_net_err_t;

/* Short, log-safe description ("tls", "dns", ...). Never contains a secret. */
const char* mos_net_err_str(mos_net_err_t err);

/* ------------------------------------------------------------------------- */
/* Service                                                                   */
/* ------------------------------------------------------------------------- */

/* Brings up NVS, the default event loop, the Wi-Fi station and the interface
 * policy. Idempotent. Does not associate with an access point by itself: call
 * mos_net_start() (preferred: applies net/mode) or mos_net_wifi_connect(). */
int mos_net_init(void);
bool mos_net_ready(void);

/* ------------------------------------------------------------------------- */
/* Wi-Fi station                                                             */
/* ------------------------------------------------------------------------- */

typedef enum {
    MOS_NET_WIFI_OFF = 0,        /* never connected, or disconnected by us */
    MOS_NET_WIFI_CONNECTING,
    MOS_NET_WIFI_CONNECTED,      /* associated and has an IPv4 address */
    MOS_NET_WIFI_RETRYING,       /* dropped; waiting for the next backoff slot */
    MOS_NET_WIFI_FAILED,         /* needs the user: bad password / incompatible AP */
} mos_net_wifi_state_t;

typedef struct {
    mos_net_wifi_state_t state;
    char ssid[33];               /* "" when unknown */
    char ip[16];                 /* dotted quad, "" when none */
    int8_t rssi;                 /* dBm, 0 when unknown */
    uint8_t channel;
    uint16_t attempts;           /* reconnect attempts since the last join */
    int last_reason;             /* esp_wifi disconnect reason, 0 when none */
    uint32_t saved_revision;    /* asynchronous save completed */
    bool save_failed;           /* connected, but secret store update failed */
} mos_net_wifi_status_t;

#define MOS_NET_WIFI_SAVED_MAX 4
typedef struct {
    unsigned count;
    char ssid[MOS_NET_WIFI_SAVED_MAX][33]; /* most recent first */
} mos_net_wifi_saved_t;

void mos_net_wifi_saved(mos_net_wifi_saved_t* out);
int mos_net_wifi_connect_saved(const char* ssid);
int mos_net_wifi_forget_saved(const char* ssid);

/* Associates with an access point and stores the credentials in the secret
 * store after acquiring an IP so the next boot can reconnect. `password` may be "" only for an open
 * network, which is refused; WPA2-PSK or better is required.
 * SSID 1..32 bytes, password 8..63 bytes (64 = raw hex PSK). */
int mos_net_wifi_connect(const char* ssid, const char* password);

/* Connects with the stored credentials. MOS_NET_ERR_STATE when none are kept. */
int mos_net_wifi_connect_stored(void);

/* Disconnects and stops reconnecting; keeps the stored credentials. */
int mos_net_wifi_disconnect(void);

/* Disconnects and erases the stored credentials. */
int mos_net_wifi_forget(void);

bool mos_net_wifi_has_credentials(void);

/* Snapshot. Refreshes IP/RSSI from the driver, never blocks on the network. */
int mos_net_wifi_status(mos_net_wifi_status_t* out);

/* Automatic reconnect with exponential backoff (default on). */
void mos_net_wifi_set_auto_reconnect(bool on);

/* Radio off while the device sleeps; false rejoins the network. An explicit
 * connect also ends the pause. Returns at once. */
int mos_net_wifi_pause(bool on);
/* The radio is stopped, so the chip may enter light sleep. */
bool mos_net_wifi_radio_off(void);

/* Low latency (WIFI_PS_NONE) while a request is in flight, modem sleep
 * (WIFI_PS_MIN_MODEM, the power-friendly default) when idle. `on` selects
 * WIFI_PS_NONE permanently, which costs battery. */
int mos_net_wifi_set_low_latency(bool on);

/* ------------------------------------------------------------------------- */
/* Wi-Fi scan (the shell's network picker)                                   */
/* ------------------------------------------------------------------------- */

typedef enum {
    MOS_NET_WIFI_AUTH_OPEN = 0, /* no security: Mos does not join these */
    MOS_NET_WIFI_AUTH_WEP,      /* legacy; Mos refuses it */
    MOS_NET_WIFI_AUTH_WPA,      /* WPA-PSK (often a mixed WPA/WPA2 AP) */
    MOS_NET_WIFI_AUTH_WPA2,     /* the common case */
    MOS_NET_WIFI_AUTH_WPA3,     /* SAE, including WPA2/WPA3 transition APs */
    MOS_NET_WIFI_AUTH_ENTERPRISE,
    MOS_NET_WIFI_AUTH_UNKNOWN,
} mos_net_wifi_auth_t;

typedef struct {
    char ssid[33];              /* NUL terminated, never empty (hidden APs are dropped) */
    int8_t rssi;                /* dBm; -50 is strong, -85 is weak */
    uint8_t channel;            /* primary 2.4 GHz channel */
    mos_net_wifi_auth_t auth;
} mos_net_wifi_ap_t;

#ifndef MOS_NET_WIFI_SCAN_MAX
#define MOS_NET_WIFI_SCAN_MAX 16 /* strongest APs kept from one scan */
#endif

/* Blocking scan of every 2.4 GHz channel: 1-3 s, longer with a busy radio.
 * The driver does the work, so call it from a worker task, never the UI task.
 * Hidden networks are dropped and one SSID seen on several APs is reported
 * once (its strongest copy); the list is sorted by signal, strongest first.
 * Returns the number of networks written to `out` (0..max), or a
 * MOS_NET_ERR_* value: MOS_NET_ERR_STATE when the station is down or a join
 * is in progress (a scan cannot start while connecting), MOS_NET_ERR_TIMEOUT,
 * MOS_NET_ERR_IO. */
int mos_net_wifi_scan(mos_net_wifi_ap_t* out, size_t max);

/* ------------------------------------------------------------------------- */
/* HTTPS transport                                                           */
/* ------------------------------------------------------------------------- */

/* caps, compile-time overridable */
#ifndef MOS_NET_HTTP_MAX_HEADERS
#define MOS_NET_HTTP_MAX_HEADERS 16
#endif
#ifndef MOS_NET_HEADER_VALUE_MAX
#define MOS_NET_HEADER_VALUE_MAX 1024
#endif
#ifndef MOS_NET_HTTP_MAX_BODY
#define MOS_NET_HTTP_MAX_BODY (256u * 1024u) /* request body */
#endif
#ifndef MOS_NET_HTTP_MAX_RESPONSE
#define MOS_NET_HTTP_MAX_RESPONSE (1024u * 1024u) /* hard cap, streams past it are cut */
#endif

typedef enum {
    MOS_NET_HTTP_STATUS = 0, /* headers complete; `status` is valid */
    MOS_NET_HTTP_HEADER,     /* one response header, name/value NUL terminated */
    MOS_NET_HTTP_DATA,       /* body bytes; `data`/`len` */
    MOS_NET_HTTP_END,        /* body complete */
} mos_net_http_event_t;

typedef struct {
    mos_net_http_event_t event;
    int status;              /* MOS_NET_HTTP_STATUS */
    const char* header_name; /* MOS_NET_HTTP_HEADER */
    const char* header_value;
    const uint8_t* data;     /* MOS_NET_HTTP_DATA; valid only during the call */
    size_t len;
    size_t total;            /* body bytes delivered so far, including this one */
} mos_net_http_chunk_t;

/* Return false to stop the transfer (the call then reports
 * MOS_NET_ERR_ABORTED). Do not block: this runs on the request's task. */
typedef bool (*mos_net_http_cb_t)(const mos_net_http_chunk_t* chunk, void* ctx);

typedef struct {
    int status;              /* HTTP status, 0 when no response arrived */
    mos_net_err_t error;     /* same value the function returns */
    size_t rx_bytes;         /* body bytes delivered */
    int32_t elapsed_ms;
    bool truncated;          /* MOS_NET_HTTP_MAX_RESPONSE reached */
} mos_net_http_result_t;

/* Runs one request.
 *
 * method        "GET", "POST", "PUT", "PATCH", "DELETE", "HEAD", "OPTIONS"
 * url           absolute; HTTPS anywhere, plain HTTP only to a private host
 * headers_blob  optional "Name: value" lines separated by CRLF or LF
 * body/body_len optional request body, sent from the caller's buffer
 * timeout_ms    whole-request budget, 1000..120000 (0 = 30000)
 * cb/ctx        optional; receives headers and body in pieces
 *
 * Returns MOS_NET_OK for a 2xx, MOS_NET_ERR_AUTH for 401/403 (or a Cloudflare
 * Access login redirect), MOS_NET_ERR_HTTP for any other status, or a transport
 * error. The status code also arrives in the MOS_NET_HTTP_STATUS event and in
 * mos_net_http_result_t. */
mos_net_err_t mos_net_http_request(const char* method, const char* url,
                                   const char* headers_blob,
                                   const void* body, size_t body_len,
                                   uint32_t timeout_ms,
                                   mos_net_http_cb_t cb, void* ctx);

/* Same, plus status/elapsed/bytes. `out` may be NULL. */
mos_net_err_t mos_net_http_request_ex(const char* method, const char* url,
                                      const char* headers_blob,
                                      const void* body, size_t body_len,
                                      uint32_t timeout_ms,
                                      mos_net_http_cb_t cb, void* ctx,
                                      mos_net_http_result_t* out);

/* ------------------------------------------------------------------------- */
/* Web fetch (built-in browser, P2-11a)                                      */
/* ------------------------------------------------------------------------- */
/* A separate native path for the built-in Web reader: GET only, bounded
 * redirect following, a session-only cookie jar and a Content-Type check.
 * The app-facing mos_net_http_request*() above is unchanged: it never follows
 * a redirect and exposes no response headers or cookies. See
 * docs/WEB-FETCH.md for the policy, limits, error model and device plan. */

#ifndef MOS_NET_FETCH_MAX_REDIRECTS
#define MOS_NET_FETCH_MAX_REDIRECTS 5
#endif
#ifndef MOS_NET_FETCH_MAX_RESPONSE
#define MOS_NET_FETCH_MAX_RESPONSE MOS_NET_HTTP_MAX_RESPONSE /* 1 MB prefix cap */
#endif
#define MOS_NET_FETCH_URL_MAX 768
#define MOS_NET_FETCH_CONTENT_TYPE_MAX 128

typedef enum {
    MOS_NET_CONTENT_NONE = 0,    /* no Content-Type on the final response */
    MOS_NET_CONTENT_HTML,        /* text/html */
    MOS_NET_CONTENT_XHTML,       /* application/xhtml+xml */
    MOS_NET_CONTENT_TEXT,        /* text/plain */
    MOS_NET_CONTENT_UNSUPPORTED, /* other, malformed or oversized media type */
} mos_net_content_t;

/* Opaque cancellation token. Initialize with mos_net_fetch_cancel_init()
 * before a fetch; mos_net_fetch_cancel() may be called from another task
 * while the fetch runs. */
typedef struct {
    int cancelled;
} mos_net_fetch_cancel_t;

void mos_net_fetch_cancel_init(mos_net_fetch_cancel_t* cancel);
void mos_net_fetch_cancel(mos_net_fetch_cancel_t* cancel);

/* Body chunks of the final 2xx response with a supported text Content-Type.
 * Return false to stop the transfer (MOS_NET_ERR_ABORTED, or *_CANCELLED when
 * the cancel token was raised). `total` is cumulative bytes delivered, at most
 * MOS_NET_FETCH_MAX_RESPONSE. Runs on the fetch task; do not block. */
typedef bool (*mos_net_fetch_data_cb_t)(const uint8_t* data, size_t len, size_t total,
                                        void* ctx);

typedef struct {
    mos_net_err_t error;      /* same value the function returns */
    int status;               /* final HTTP status, 0 when none arrived */
    char final_url[MOS_NET_FETCH_URL_MAX]; /* last absolute URL addressed */
    char content_type[MOS_NET_FETCH_CONTENT_TYPE_MAX]; /* final Content-Type, or "" */
    mos_net_content_t content; /* classification of content_type */
    size_t rx_bytes;          /* body bytes delivered (<= MOS_NET_FETCH_MAX_RESPONSE) */
    int32_t elapsed_ms;
    uint8_t redirects;        /* redirects followed */
    bool truncated;           /* cap reached: delivered body is a valid prefix */
} mos_net_fetch_result_t;

/* One validated, bounded, redirect-following GET for the built-in browser.
 * Call from a worker task, never the UI task. `url` must be an absolute
 * http:// or https:// URL (plain http only to a private host); relative URLs
 * and redirect Locations are resolved internally. Non-2xx response bodies are
 * never delivered. `timeout_ms` is the whole-fetch budget (0 = 30000, clamped
 * 1000..120000). `cancel` and `out` may be NULL; `cb` may be NULL (discard).
 * On MOS_NET_ERR_TOO_LARGE with truncated == true, the rx_bytes delivered are
 * the response prefix (up to the cap); on other errors the delivered data is
 * not a complete response. Cookies live in a component-owned session-only jar
 * and are sent only to matching host/path/secure contexts. */
mos_net_err_t mos_net_fetch_get(const char* url, uint32_t timeout_ms,
                                mos_net_fetch_cancel_t* cancel,
                                mos_net_fetch_data_cb_t cb, void* ctx,
                                mos_net_fetch_result_t* out);

/* Clears the session cookie jar (call when the Web feature exits). Call only
 * while no fetch is running: a fetch runs on a worker task and its caller
 * serializes fetches; this function is not synchronized with an active one. */
void mos_net_fetch_clear_cookies(void);

/* Resolves a link target (absolute, protocol-relative, root-relative, relative
 * path/query; any fragment is stripped) against the current page's absolute
 * URL for the built-in Web browser. Writes a canonical absolute http/https URL
 * to `out`. Returns MOS_NET_OK, MOS_NET_ERR_DENIED for another scheme or for a
 * plain-http target refused by the network policy, and MOS_NET_ERR_ARG for a
 * malformed or over-long URL. The parser should only pass link targets here;
 * it does not fetch anything. */
mos_net_err_t mos_net_fetch_resolve_link(const char* base_url, const char* link,
                                         char* out, size_t cap);

/* ------------------------------------------------------------------------- */
/* Status for the UI (OpenCode app: "unreachable / token rejected / ok")      */
/* ------------------------------------------------------------------------- */

typedef enum {
    MOS_NET_HOST_UNKNOWN = 0,   /* never probed */
    MOS_NET_HOST_OK,            /* 2xx from the probe URL */
    MOS_NET_HOST_NO_WIFI,
    MOS_NET_HOST_UNREACHABLE,   /* DNS, connect, TLS or timeout */
    MOS_NET_HOST_AUTH_REJECTED, /* 401/403 or a Cloudflare Access login redirect */
    MOS_NET_HOST_HTTP_ERROR,    /* reachable, non-2xx, non-auth */
} mos_net_host_state_t;

typedef struct {
    mos_net_wifi_status_t wifi;
    mos_net_host_state_t host;
    mos_net_err_t error;       /* last probe's transport error */
    int http_status;           /* last probe's HTTP status, 0 = none */
    int32_t latency_ms;
    int64_t checked_at_ms;     /* esp_timer_get_time()/1000, 0 = never */
} mos_net_status_t;

/* Wi-Fi snapshot plus the cached result of the last probe. No traffic. */
int mos_net_status(mos_net_status_t* out);

/* GETs `url` with `headers_blob` (the same Cloudflare Access headers the app
 * uses) and records reachability in the cached status. Blocks for up to
 * timeout_ms. Returns MOS_NET_OK when the host answered 2xx, MOS_NET_ERR_AUTH
 * for 401/403 or a Cloudflare Access login redirect, and a transport error
 * otherwise. `out` (optional) carries the full snapshot. */
int mos_net_probe(const char* url, const char* headers_blob, uint32_t timeout_ms,
                  mos_net_status_t* out);

/* ------------------------------------------------------------------------- */
/* Redaction (SECURITY.md rule 3)                                       */
/* ------------------------------------------------------------------------- */

/* Copies a URL with credential-bearing query values replaced by REDACTED and
 * any userinfo dropped. Always a valid, truncated C string. */
void mos_net_redact_url(const char* url, char* out, size_t cap);

/* Copies a "Name: value" header blob with Authorization, Cookie,
 * CF-Access-Client-Secret and friends replaced by REDACTED. */
void mos_net_redact_headers(const char* headers, char* out, size_t cap);

/* ------------------------------------------------------------------------- */
/* Interface selection: Wi-Fi + cellular (W24, phase 1 data)                  */
/* ------------------------------------------------------------------------- */
/* Both interfaces can be up at the same time. One of them is the default
 * route; that decision is made here, not by the apps:
 *
 *   auto      Wi-Fi while it is connected, cellular when it is not
 *   wifi      Wi-Fi only; the cellular data path is stopped
 *   cellular  cellular data; the Wi-Fi station is disconnected
 *
 * The mode is persisted in NVS ("net"/"mode") so it survives a reboot. The
 * vendor firmware swaps board objects and asks for a restart when the user
 * changes it; Mos applies the change live, but a restart is still the cleanest
 * way to make every cached client re-read the route. */

typedef enum {
    MOS_NET_MODE_AUTO = 0,     /* Wi-Fi preferred, cellular fallback */
    MOS_NET_MODE_WIFI = 1,     /* Wi-Fi only */
    MOS_NET_MODE_CELLULAR = 2, /* cellular data only */
} mos_net_mode_t;

typedef enum {
    MOS_NET_LINK_NONE = 0, /* nothing has a route */
    MOS_NET_LINK_WIFI,
    MOS_NET_LINK_CELLULAR,
} mos_net_link_t;

/* Applies the persisted mode: joins the stored Wi-Fi network and/or starts the
 * cellular data path. Call once after mos_net_init() and mos_cellular_init().
 * Non-blocking for the associations; the NVS read happens inline, so call it
 * from the boot task or a worker, not the UI thread. */
int mos_net_start(void);

/* Changes and persists the mode, then applies it live. Refused with
 * MOS_NET_ERR_STATE when cellular is requested and the unit's hardware probe
 * already says Wi-Fi only. May read NVS and reconfigure the radios; call it
 * from a worker task, not the UI thread. */
int mos_net_set_mode(mos_net_mode_t mode);
mos_net_mode_t mos_net_mode(void);

/* Interface that currently carries traffic (cached, no traffic). */
mos_net_link_t mos_net_active_link(void);

/* The modem's own status snapshot is in mos_cellular.h: include that header
 * where the settings page needs SIM/registration/signal detail. */

#ifdef __cplusplus
}
#endif
