/* Log redaction for network activity (SECURITY.md rule 3). Pure C, unit
 * tested on the host. The rules are deliberately conservative: when a name
 * could hold a credential it is redacted, and a value that looks like a token
 * (tskey-..., a JWT, "Bearer ...") is redacted even inside an unknown name. */
#include <stdio.h>
#include <string.h>

#include "mos_net.h"

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

static bool name_is(const char* name, size_t len, const char* want) {
    if (len != strlen(want)) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        if (lower(name[i]) != want[i]) {
            return false;
        }
    }
    return true;
}

static bool name_in(const char* name, size_t len, const char* const* list) {
    for (size_t i = 0; list[i] != NULL; ++i) {
        if (name_is(name, len, list[i])) {
            return true;
        }
    }
    return false;
}

/* Cloudflare Access service tokens are what the OpenCode path carries; they
 * must never reach a log line. */
static const char* const kSensitiveHeaders[] = {
    "authorization",
    "proxy-authorization",
    "cookie",
    "set-cookie",
    "cf-access-client-secret",
    "cf-access-jwt-assertion",
    "x-api-key",
    "x-auth-token",
    "x-access-token",
    "x-csrf-token",
    "x-amz-security-token",
    "private-token",
    NULL,
};

static const char* const kSensitiveParams[] = {
    "token", "access_token", "refresh_token", "id_token", "api_key", "apikey",
    "key", "secret", "client_secret", "password", "passwd", "pwd", "sig",
    "signature", "auth", "authorization", "code", "session", "cookie",
    "state", NULL,
};

static size_t put(char* out, size_t cap, size_t used, const char* text, size_t len) {
    if (used + len >= cap) {
        len = cap > used + 1 ? cap - used - 1 : 0;
    }
    if (len > 0) {
        memcpy(out + used, text, len);
        used += len;
    }
    out[used] = '\0';
    return used;
}

static bool looks_like_token(const char* text, size_t len) {
    if (len >= 10 && strncmp(text, "tskey-", 6) == 0) {
        return true;
    }
    if (len >= 7 && (strncmp(text, "Bearer ", 7) == 0 || strncmp(text, "bearer ", 7) == 0)) {
        return true;
    }
    /* A JWT: three dot-separated base64url runs, the first starting "eyJ". */
    if (len >= 20 && strncmp(text, "eyJ", 3) == 0) {
        size_t dots = 0;
        for (size_t i = 0; i < len; ++i) {
            if (text[i] == '.') {
                ++dots;
            }
        }
        if (dots >= 2) {
            return true;
        }
    }
    return false;
}

void mos_net_redact_url(const char* url, char* out, size_t cap) {
    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (url == NULL) {
        return;
    }
    const char* query = strchr(url, '?');
    const char* fragment = strchr(url, '#');
    /* With no query or fragment the authority still needs its userinfo removed. */
    const char* base_end = query != NULL ? query : fragment != NULL ? fragment : url + strlen(url);
    size_t used = 0;
    const char* scheme = strstr(url, "://");
    if (scheme != NULL && scheme + 3 <= base_end) { /* "://" inside the query is not a scheme */
        const char* authority = scheme + 3;
        const char* at = memchr(authority, '@', (size_t)(base_end - authority));
        if (at != NULL) {
            used = put(out, cap, used, url, (size_t)(authority - url));
            used = put(out, cap, used, "REDACTED@", 9);
            used = put(out, cap, used, at + 1, (size_t)(base_end - at - 1));
        } else {
            used = put(out, cap, used, url, (size_t)(base_end - url));
        }
    } else {
        used = put(out, cap, used, url, (size_t)(base_end - url));
    }
    if (query == NULL) {
        if (fragment != NULL) {
            put(out, cap, used, fragment, strlen(fragment));
        }
        return;
    }
    used = put(out, cap, used, "?", 1);
    const char* p = query + 1;
    const char* end = fragment != NULL ? fragment : url + strlen(url);
    bool first = true;
    while (p < end) {
        const char* amp = memchr(p, '&', (size_t)(end - p));
        const char* pair_end = amp != NULL ? amp : end;
        const char* eq = memchr(p, '=', (size_t)(pair_end - p));
        const char* name = p;
        size_t name_len = eq != NULL ? (size_t)(eq - p) : (size_t)(pair_end - p);
        used = put(out, cap, used, first ? "" : "&", first ? 0 : 1);
        used = put(out, cap, used, name, name_len);
        if (eq != NULL) {
            const char* value = eq + 1;
            size_t value_len = (size_t)(pair_end - value);
            used = put(out, cap, used, "=", 1);
            if (name_in(name, name_len, kSensitiveParams) ||
                looks_like_token(value, value_len)) {
                used = put(out, cap, used, "REDACTED", 8);
            } else {
                used = put(out, cap, used, value, value_len);
            }
        }
        first = false;
        if (amp == NULL) {
            break;
        }
        p = amp + 1;
    }
    if (fragment != NULL) {
        put(out, cap, used, fragment, strlen(fragment));
    }
}

void mos_net_redact_headers(const char* headers, char* out, size_t cap) {
    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (headers == NULL) {
        return;
    }
    size_t used = 0;
    const char* p = headers;
    while (*p != '\0') {
        const char* eol = strchr(p, '\n');
        size_t line_len = eol != NULL ? (size_t)(eol - p) : strlen(p);
        size_t content_len = line_len;
        if (content_len > 0 && p[content_len - 1] == '\r') {
            --content_len;
        }
        const char* colon = memchr(p, ':', content_len);
        if (colon != NULL) {
            size_t name_len = (size_t)(colon - p);
            const char* value = colon + 1;
            size_t value_len = content_len > name_len ? content_len - name_len - 1 : 0;
            while (value_len > 0 && (*value == ' ' || *value == '\t')) {
                ++value;
                --value_len;
            }
            used = put(out, cap, used, p, name_len);
            used = put(out, cap, used, ": ", 2);
            if (name_in(p, name_len, kSensitiveHeaders) ||
                looks_like_token(value, value_len)) {
                used = put(out, cap, used, "REDACTED", 8);
            } else {
                used = put(out, cap, used, value, value_len);
            }
        } else {
            used = put(out, cap, used, p, content_len);
        }
        used = put(out, cap, used, "\r\n", 2);
        if (eol == NULL) {
            break;
        }
        p = eol + 1;
    }
}
