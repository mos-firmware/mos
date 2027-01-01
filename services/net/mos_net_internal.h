#pragma once
/* Internal helpers shared by the net component and its host tests.
 * Nothing here includes an ESP-IDF header, so `host_test/` can build it with a
 * plain C compiler. Not part of the public contract. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mos_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Component internal entry points (defined on the device only)              */
/* ------------------------------------------------------------------------- */

int mos_net_wifi_init(void);
bool mos_net_wifi_ready(void);

/* Interface selection (mos_net_cell.c, device only). */
int mos_net_cell_init(void);
void mos_net_route_update(void);

/* ------------------------------------------------------------------------- */
/* "Name: value" header blobs                                                */
/* ------------------------------------------------------------------------- */

typedef struct {
    const char* name;  /* points into the blob, not NUL terminated */
    size_t name_len;
    const char* value;
    size_t value_len;  /* trailing spaces removed */
} mos_net_hdr_t;

/* Splits a blob of "Name: value" lines (CRLF or LF, blank lines ignored).
 * Returns the number of headers written, or -1 when the blob is malformed
 * (a line without a colon, a control byte in a name, a line longer than 1024
 * bytes) or holds more than `max` headers. */
int mos_net_headers_parse(const char* blob, mos_net_hdr_t* out, int max);

/* ------------------------------------------------------------------------- */
/* Wi-Fi scan list (pure, host-tested)                                       */
/* ------------------------------------------------------------------------- */

/* One access point as the driver reported it, flattened so the merge logic
 * does not need an ESP-IDF type. */
typedef struct {
    const char* ssid;           /* NUL terminated; "" or NULL = hidden */
    int rssi;                   /* dBm */
    int channel;
    int auth;                   /* mos_net_wifi_auth_t */
} mos_net_scan_hit_t;

/* Drops hidden and empty SSIDs, truncates names to 32 bytes, keeps only the
 * strongest copy of an SSID seen on several APs, and orders the result by
 * signal strength (strongest first). `max` bounds the output; when more APs
 * were seen, the strongest `max` survive. Returns the number written. */
int mos_net_scan_merge(const mos_net_scan_hit_t* hits, size_t count,
                       mos_net_wifi_ap_t* out, size_t max);

/* ------------------------------------------------------------------------- */
/* Absolute URLs                                                             */
/* ------------------------------------------------------------------------- */

typedef struct {
    bool https;
    char host[128];
    uint16_t port;
    char path[512]; /* path + query, always starts with '/' */
} mos_net_url_t;

/* Splits an absolute URL. Rejects userinfo ("user:pass@"), fragments, spaces
 * and control bytes. `path` falls back to "/". Returns false on a malformed
 * URL. */
bool mos_net_url_parse(const char* url, mos_net_url_t* out);

/* True for 127/8, 10/8, 192.168/16, 172.16/12, 169.254/16, ::1 and fc00::/7,
 * plus the names "localhost" and "*.localhost". */
bool mos_net_host_is_private(const char* host);

/* SECURITY.md rule 2: HTTPS always, plain HTTP only to a private host. */
bool mos_net_url_allowed(const char* url);

#ifdef __cplusplus
}
#endif
