#pragma once
/* URL policy shared by the app HTTP client and host tests:
 * HTTPS anywhere; plain HTTP only to private/link-local hosts.
 */
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char scheme[8];   /* "https", "http" */
    char host[128];
    uint16_t port;
    char path[512];   /* path + query, always starts with '/' */
    bool https;
} mos_url_t;

/* Splits an absolute URL. Rejects userinfo, spaces, fragments and bad ports. */
bool mos_url_parse(const char* url, mos_url_t* out);

/* True for 127/8, 10/8, 192.168/16, 172.16/12, 169.254/16, ::1, fc00::/7,
 * and the names "localhost" / "*.localhost". */
bool mos_url_host_is_private(const char* host);

/* The security rule: HTTPS always; HTTP only for private hosts. */
bool mos_url_allowed(const char* url);

#ifdef __cplusplus
}
#endif
