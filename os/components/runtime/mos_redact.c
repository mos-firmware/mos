/* Redaction helpers: never log Authorization/Cookie values or token-ish query
 * parameters on the app's behalf. */
#include <stdio.h>
#include <string.h>

#include "mos_redact.h"

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool name_in(const char* name, size_t len, const char* const* list) {
    for (size_t i = 0; list[i] != NULL; ++i) {
        size_t want = strlen(list[i]);
        if (want == len) {
            bool same = true;
            for (size_t j = 0; j < len; ++j) {
                if (lower(name[j]) != list[i][j]) {
                    same = false;
                    break;
                }
            }
            if (same) {
                return true;
            }
        }
    }
    return false;
}

static const char* const kSensitiveParams[] = {
    "token", "access_token", "refresh_token", "id_token", "api_key", "apikey",
    "key", "secret", "client_secret", "password", "passwd", "pwd", "sig",
    "signature", "auth", "authorization", "code", "session", "cookie", NULL,
};

static const char* const kSensitiveHeaders[] = {
    "authorization", "proxy-authorization", "cookie", "set-cookie", "x-api-key",
    "x-auth-token", "x-csrf-token", "x-access-token", "cf-access-client-secret",
    NULL,
};

static size_t append(char* out, size_t cap, size_t used, const char* text,
                     size_t len) {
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

void mos_redact_url(const char* url, char* out, size_t cap) {
    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (url == NULL) {
        return;
    }
    const char* query = strchr(url, '?');
    const char* fragment = strchr(url, '#');
    const char* base_end = query != NULL ? query : fragment;
    size_t used = 0;
    if (base_end == NULL) {
        append(out, cap, used, url, strlen(url));
        return;
    }
    /* Drop userinfo from the authority if it is present. */
    const char* scheme = strstr(url, "://");
    if (scheme != NULL) {
        const char* authority = scheme + 3;
        const char* at = memchr(authority, '@', (size_t)(base_end - authority));
        if (at != NULL) {
            used = append(out, cap, used, url, (size_t)(authority - url));
            used = append(out, cap, used, "REDACTED@", 9);
            used = append(out, cap, used, at + 1, (size_t)(base_end - at - 1));
        } else {
            used = append(out, cap, used, url, (size_t)(base_end - url));
        }
    } else {
        used = append(out, cap, used, url, (size_t)(base_end - url));
    }
    if (query == NULL) {
        if (fragment != NULL) {
            append(out, cap, used, fragment, strlen(fragment));
        }
        return;
    }
    used = append(out, cap, used, "?", 1);
    const char* p = query + 1;
    const char* end = fragment != NULL ? fragment : url + strlen(url);
    bool first = true;
    while (p < end) {
        const char* amp = memchr(p, '&', (size_t)(end - p));
        const char* pair_end = amp != NULL ? amp : end;
        const char* eq = memchr(p, '=', (size_t)(pair_end - p));
        const char* name = p;
        size_t name_len = eq != NULL ? (size_t)(eq - p) : (size_t)(pair_end - p);
        used = append(out, cap, used, first ? "" : "&", first ? 0 : 1);
        used = append(out, cap, used, name, name_len);
        if (eq != NULL) {
            used = append(out, cap, used, "=", 1);
            if (name_in(name, name_len, kSensitiveParams)) {
                used = append(out, cap, used, "REDACTED", 8);
            } else {
                used = append(out, cap, used, eq + 1, (size_t)(pair_end - eq - 1));
            }
        }
        first = false;
        if (amp == NULL) {
            break;
        }
        p = amp + 1;
    }
    if (fragment != NULL) {
        append(out, cap, used, fragment, strlen(fragment));
    }
}

void mos_redact_headers(const char* headers, char* out, size_t cap) {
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
            if (name_in(p, name_len, kSensitiveHeaders)) {
                used = append(out, cap, used, p, name_len);
                used = append(out, cap, used, ": REDACTED", 10);
            } else {
                used = append(out, cap, used, p, content_len);
            }
        } else {
            used = append(out, cap, used, p, content_len);
        }
        used = append(out, cap, used, "\r\n", 2);
        if (eol == NULL) {
            break;
        }
        p = eol + 1;
    }
}
