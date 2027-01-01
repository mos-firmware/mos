/* Header-blob and URL parsing. Pure C: no ESP-IDF, unit tested on the host. */
#include <stdio.h>
#include <string.h>

#include "mos_net_internal.h"

#define MOS_NET_LINE_MAX 1024

static bool is_blank(char c) { return c == ' ' || c == '\t'; }

static bool control_in(const char* text, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x20 || c == 0x7F) {
            return true;
        }
    }
    return false;
}

int mos_net_headers_parse(const char* blob, mos_net_hdr_t* out, int max) {
    if (blob == NULL || out == NULL || max <= 0) {
        return -1;
    }
    int count = 0;
    const char* p = blob;
    while (*p != '\0') {
        const char* eol = strchr(p, '\n');
        size_t line_len = eol != NULL ? (size_t)(eol - p) : strlen(p);
        if (line_len > MOS_NET_LINE_MAX) {
            return -1;
        }
        size_t content_len = line_len;
        if (content_len > 0 && p[content_len - 1] == '\r') {
            --content_len;
        }
        if (content_len > 0) {
            const char* colon = memchr(p, ':', content_len);
            if (colon == NULL) {
                return -1;
            }
            const char* name = p;
            size_t name_len = (size_t)(colon - p);
            while (name_len > 0 && is_blank(name[name_len - 1])) {
                --name_len;
            }
            if (name_len == 0 || control_in(name, name_len) ||
                memchr(name, ' ', name_len) != NULL) {
                return -1;
            }
            const char* value = colon + 1;
            size_t value_len = (size_t)(p + content_len - value);
            while (value_len > 0 && is_blank(*value)) {
                ++value;
                --value_len;
            }
            while (value_len > 0 && is_blank(value[value_len - 1])) {
                --value_len;
            }
            if (control_in(value, value_len)) {
                return -1;
            }
            if (count >= max) {
                return -1;
            }
            out[count].name = name;
            out[count].name_len = name_len;
            out[count].value = value;
            out[count].value_len = value_len;
            ++count;
        }
        if (eol == NULL) {
            break;
        }
        p = eol + 1;
    }
    return count;
}

/* ------------------------------------------------------------------------- */

static bool copy_field(char* out, size_t cap, const char* start, size_t len) {
    if (len == 0 || len >= cap) {
        return false;
    }
    memcpy(out, start, len);
    out[len] = '\0';
    return true;
}

bool mos_net_host_is_private(const char* host) {
    if (host == NULL || host[0] == '\0') {
        return false;
    }
    size_t len = strlen(host);
    if (strcmp(host, "localhost") == 0) {
        return true;
    }
    if (len > 10 && strcmp(host + len - 10, ".localhost") == 0) {
        return true;
    }
    /* An IPv6 literal arrives without brackets from mos_net_url_parse. */
    if (strcmp(host, "::1") == 0) {
        return true;
    }
    if (len >= 3 && (host[0] == 'f' || host[0] == 'F') &&
        (host[1] == 'c' || host[1] == 'C' || host[1] == 'd' || host[1] == 'D') &&
        strchr(host, ':') != NULL) {
        return true; /* fc00::/7 (first byte 0xfc or 0xfd) */
    }
    unsigned a = 0, b = 0, c = 0, d = 0;
    char tail = 0;
    if (sscanf(host, "%3u.%3u.%3u.%3u%c", &a, &b, &c, &d, &tail) != 4) {
        return false;
    }
    if (a > 255 || b > 255 || c > 255 || d > 255) {
        return false;
    }
    if (a == 127) {
        return true;
    }
    if (a == 10) {
        return true;
    }
    if (a == 192 && b == 168) {
        return true;
    }
    if (a == 172 && b >= 16 && b <= 31) {
        return true;
    }
    if (a == 169 && b == 254) {
        return true; /* link local */
    }
    return false;
}

static bool parse_port(const char* text, uint16_t* out) {
    unsigned long value = 0;
    size_t digits = 0;
    while (text[digits] >= '0' && text[digits] <= '9') {
        value = value * 10 + (unsigned long)(text[digits] - '0');
        if (value > 65535) {
            return false;
        }
        ++digits;
    }
    if (digits == 0 || text[digits] != '\0' || value == 0) {
        return false;
    }
    *out = (uint16_t)value;
    return true;
}

bool mos_net_url_parse(const char* url, mos_net_url_t* out) {
    if (url == NULL || out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    const char* legacy = strstr(url, "://");
    const char* authority;
    if (legacy == NULL) {
        return false;
    }
    size_t scheme_len = (size_t)(legacy - url);
    if (scheme_len == 5 && strncmp(url, "https", 5) == 0) {
        out->https = true;
    } else if (scheme_len == 4 && strncmp(url, "http", 4) == 0) {
        out->https = false;
    } else {
        return false;
    }
    authority = legacy + 3;
    if (control_in(url, strlen(url)) || strchr(authority, ' ') != NULL ||
        strchr(url, '#') != NULL) {
        return false;
    }
    const char* end = authority;
    while (*end != '\0' && *end != '/' && *end != '?') {
        ++end;
    }
    const char* at = memchr(authority, '@', (size_t)(end - authority));
    if (at != NULL) {
        return false; /* userinfo is a credential in a URL: refuse it */
    }
    const char* colon = memchr(authority, ':', (size_t)(end - authority));
    const char* host_end = colon != NULL ? colon : end;
    if (*authority == '[') {
        /* [v6]:port */
        const char* bracket = memchr(authority, ']', (size_t)(end - authority));
        if (bracket == NULL) {
            return false;
        }
        if (!copy_field(out->host, sizeof(out->host), authority + 1,
                        (size_t)(bracket - authority - 1))) {
            return false;
        }
        host_end = bracket + 1;
        if (host_end < end) {
            if (*host_end != ':') {
                return false;
            }
            const char* port_text = host_end + 1;
            size_t port_len = (size_t)(end - port_text);
            if (port_len == 0 || port_len > 5) {
                return false;
            }
            char port[6];
            memcpy(port, port_text, port_len);
            port[port_len] = '\0';
            if (!parse_port(port, &out->port)) {
                return false;
            }
        }
    } else {
        if (!copy_field(out->host, sizeof(out->host), authority,
                        (size_t)(host_end - authority))) {
            return false;
        }
        if (colon != NULL) {
            const char* port_text = colon + 1;
            size_t port_len = (size_t)(end - port_text);
            if (port_len == 0 || port_len > 5) {
                return false;
            }
            char port[6];
            memcpy(port, port_text, port_len);
            port[port_len] = '\0';
            if (!parse_port(port, &out->port)) {
                return false;
            }
        }
    }
    if (out->port == 0) {
        out->port = out->https ? 443 : 80;
    }
    if (*end == '\0' || *end == '?') {
        snprintf(out->path, sizeof(out->path), "/%.480s", end);
    } else if (!copy_field(out->path, sizeof(out->path), end, strlen(end))) {
        return false;
    }
    return true;
}

bool mos_net_url_allowed(const char* url) {
    mos_net_url_t parsed;
    if (!mos_net_url_parse(url, &parsed)) {
        return false;
    }
    return parsed.https || mos_net_host_is_private(parsed.host);
}
