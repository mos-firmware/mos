/* URL parsing + the "plain HTTP only on the LAN" rule from SECURITY.md. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "mos_netpolicy.h"

static bool starts_with_ci(const char* text, const char* prefix) {
    while (*prefix != '\0') {
        char a = *text++;
        char b = *prefix++;
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

bool mos_url_parse(const char* url, mos_url_t* out) {
    if (url == NULL || out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    const char* scheme_end = strstr(url, "://");
    if (scheme_end == NULL || (size_t)(scheme_end - url) >= sizeof(out->scheme)) {
        return false;
    }
    size_t scheme_len = (size_t)(scheme_end - url);
    memcpy(out->scheme, url, scheme_len);
    out->scheme[scheme_len] = '\0';
    if (strcmp(out->scheme, "https") != 0 && strcmp(out->scheme, "http") != 0) {
        return false;
    }
    out->https = strcmp(out->scheme, "https") == 0;
    const char* authority = scheme_end + 3;
    const char* slash = strchr(authority, '/');
    const char* query = strchr(authority, '?');
    const char* end = slash;
    if (end == NULL || (query != NULL && query < end)) {
        end = query;
    }
    size_t authority_len = end != NULL ? (size_t)(end - authority)
                                       : strlen(authority);
    if (authority_len == 0 || authority_len >= 200) {
        return false;
    }
    char authority_text[200];
    memcpy(authority_text, authority, authority_len);
    authority_text[authority_len] = '\0';
    if (strchr(authority_text, '@') != NULL) {
        return false; /* no userinfo: credentials never go in the URL */
    }
    if (strpbrk(authority_text, " \t\r\n#") != NULL) {
        return false;
    }
    char* host = authority_text;
    char* port_text = NULL;
    if (authority_text[0] == '[') {
        char* close = strchr(authority_text, ']');
        if (close == NULL) {
            return false;
        }
        *close = '\0';
        host = authority_text + 1;
        if (close[1] == ':') {
            port_text = close + 2;
        } else if (close[1] != '\0') {
            return false;
        }
    } else {
        char* colon = strchr(authority_text, ':');
        if (colon != NULL) {
            *colon = '\0';
            port_text = colon + 1;
        }
    }
    size_t host_len = strlen(host);
    if (host_len == 0 || host_len >= sizeof(out->host)) {
        return false;
    }
    memcpy(out->host, host, host_len + 1);
    out->port = out->https ? 443 : 80;
    if (port_text != NULL && port_text[0] != '\0') {
        char* endptr = NULL;
        long port = strtol(port_text, &endptr, 10);
        if (endptr == port_text || *endptr != '\0' || port <= 0 || port > 65535) {
            return false;
        }
        out->port = (uint16_t)port;
    }
    const char* path = end;
    if (path == NULL || path[0] == '\0') {
        snprintf(out->path, sizeof(out->path), "/");
    } else if (path[0] == '?') {
        snprintf(out->path, sizeof(out->path), "/%s", path);
    } else {
        snprintf(out->path, sizeof(out->path), "%s", path);
    }
    if (strchr(out->path, '#') != NULL || strchr(out->path, ' ') != NULL ||
        strchr(out->path, '\r') != NULL || strchr(out->path, '\n') != NULL) {
        return false;
    }
    return true;
}

static bool ipv4_private(const char* host) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    char tail = 0;
    if (sscanf(host, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4) {
        return false;
    }
    if (a > 255 || b > 255 || c > 255 || d > 255) {
        return false;
    }
    if (a == 10 || a == 127) {
        return true;
    }
    if (a == 192 && b == 168) {
        return true;
    }
    if (a == 172 && b >= 16 && b <= 31) {
        return true;
    }
    if (a == 169 && b == 254) {
        return true;
    }
    if (a == 0) {
        return true; /* 0.0.0.0 */
    }
    return false;
}

bool mos_url_host_is_private(const char* host) {
    if (host == NULL || host[0] == '\0') {
        return false;
    }
    if (starts_with_ci(host, "localhost")) {
        return true;
    }
    size_t len = strlen(host);
    if (len > 10 && starts_with_ci(host + len - 10, ".localhost")) {
        return true;
    }
    if (ipv4_private(host)) {
        return true;
    }
    if (host[0] == '[') {
        ++host;
    }
    if (strcmp(host, "::1") == 0 || strcmp(host, "0:0:0:0:0:0:0:1") == 0) {
        return true;
    }
    if (starts_with_ci(host, "fc") || starts_with_ci(host, "fd")) {
        /* fc00::/7 unique local addresses */
        return strchr(host, ':') != NULL;
    }
    if (starts_with_ci(host, "fe80")) {
        return true;
    }
    return false;
}

bool mos_url_allowed(const char* url) {
    mos_url_t parsed;
    if (!mos_url_parse(url, &parsed)) {
        return false;
    }
    if (parsed.https) {
        return true;
    }
    return mos_url_host_is_private(parsed.host);
}
