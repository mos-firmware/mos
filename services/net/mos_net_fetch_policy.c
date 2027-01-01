/* Pure Web-fetch policy helpers (P2-11a): URL resolution, Content-Type and
 * status classification. No ESP-IDF, no allocation; host tested. */
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "mos_net_fetch_policy.h"
#include "mos_net_internal.h"

static bool is_alpha(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool is_digit(unsigned char c) { return c >= '0' && c <= '9'; }

static bool ci_equal_len(const char* text, size_t len, const char* lower) {
    if (len != strlen(lower)) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        if (c != (unsigned char)lower[i]) {
            return false;
        }
    }
    return true;
}

static bool append_n(char* out, size_t cap, size_t* used, const char* text, size_t len) {
    if (len >= cap - *used) {
        return false;
    }
    memcpy(out + *used, text, len);
    *used += len;
    out[*used] = '\0';
    return true;
}

static bool append_str(char* out, size_t cap, size_t* used, const char* text) {
    return append_n(out, cap, used, text, strlen(text));
}

static bool has_bad_url_char(const char* text, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x20 || c == 0x7F || c == ' ') {
            return true;
        }
    }
    return false;
}

typedef enum {
    REF_SCHEME_NONE = 0,
    REF_SCHEME_HTTP,
    REF_SCHEME_HTTPS,
    REF_SCHEME_OTHER,
    REF_SCHEME_BAD,
} ref_scheme_t;

/* A valid scheme begins with ALPHA and continues with ALPHA/DIGIT/+-. up to
 * the first colon. A colon before any slash/question mark makes an absolute
 * reference (RFC 3986); anything malformed is rejected. */
static ref_scheme_t reference_scheme(const char* ref, size_t len, size_t* colon_out) {
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)ref[i];
        if (c == ':') {
            break;
        }
        if (c == '/' || c == '?') {
            return REF_SCHEME_NONE;
        }
        if (i == 0) {
            if (!is_alpha(c)) {
                return REF_SCHEME_NONE;
            }
        } else if (!(is_alpha(c) || is_digit(c) || c == '+' || c == '-' || c == '.')) {
            return REF_SCHEME_NONE;
        }
        ++i;
    }
    if (i >= len) {
        return REF_SCHEME_NONE;
    }
    if (i == 0) {
        return REF_SCHEME_BAD;
    }
    if (colon_out != NULL) {
        *colon_out = i;
    }
    if (ci_equal_len(ref, i, "http")) {
        return REF_SCHEME_HTTP;
    }
    if (ci_equal_len(ref, i, "https")) {
        return REF_SCHEME_HTTPS;
    }
    return REF_SCHEME_OTHER;
}

/* Normalizes the path part of a canonical-looking absolute URL in place:
 * ensures a leading '/', removes dot segments (collapsing duplicate slashes),
 * keeps the query and leaves the authority untouched. */
static bool normalize_url_path(char* raw, size_t cap) {
    char* scheme = strstr(raw, "://");
    if (scheme == NULL) {
        return false;
    }
    char* path = scheme + 3;
    while (*path != '\0' && *path != '/' && *path != '?') {
        ++path;
    }
    size_t len = strlen(raw);
    if (*path == '?') {
        if (len + 1 >= cap) {
            return false;
        }
        memmove(path + 1, path, len - (size_t)(path - raw) + 1);
        *path = '/';
    } else if (*path == '\0') {
        if (len + 1 >= cap) {
            return false;
        }
        *path = '/';
        path[1] = '\0';
    }
    const char* query = strchr(path, '?');
    size_t qpos = query != NULL ? (size_t)(query - raw) : strlen(raw);
    size_t p0 = (size_t)(path - raw);
    size_t ri = p0;
    size_t wi = p0;
    while (ri < qpos) {
        size_t seg_start = ri + 1;
        size_t seg_end = seg_start;
        while (seg_end < qpos && raw[seg_end] != '/') {
            ++seg_end;
        }
        size_t seg_len = seg_end - seg_start;
        bool last = seg_end == qpos;
        if (seg_len == 0) {
            if (last) {
                if (wi == p0) {
                    raw[wi++] = '/';
                } else if (raw[wi - 1] != '/') {
                    raw[wi++] = '/';
                }
            }
        } else if (seg_len == 1 && raw[seg_start] == '.') {
            if (last) {
                if (wi == p0) {
                    raw[wi++] = '/';
                } else if (raw[wi - 1] != '/') {
                    raw[wi++] = '/';
                }
            }
        } else if (seg_len == 2 && raw[seg_start] == '.' && raw[seg_start + 1] == '.') {
            if (wi > p0) {
                while (wi > p0 && raw[wi - 1] != '/') {
                    --wi;
                }
                if (wi > p0) {
                    --wi;
                }
            }
            if (last) {
                if (wi == p0) {
                    raw[wi++] = '/';
                } else if (raw[wi - 1] != '/') {
                    raw[wi++] = '/';
                }
            }
        } else {
            if (wi == p0 || raw[wi - 1] != '/') {
                raw[wi++] = '/';
            }
            for (size_t k = 0; k < seg_len; ++k) {
                raw[wi++] = raw[seg_start + k];
            }
        }
        ri = seg_end;
    }
    if (wi == p0) {
        raw[wi++] = '/';
    }
    size_t tail = strlen(raw + qpos);
    if (wi < qpos) {
        memmove(raw + wi, raw + qpos, tail + 1);
    }
    return true;
}

mos_net_url_resolve_t mos_net_url_resolve(const char* base, const char* ref, char* out,
                                         size_t cap) {
    if (ref == NULL || out == NULL || cap == 0) {
        return MOS_NET_URL_RESOLVE_BAD;
    }
    out[0] = '\0';
    size_t ref_len = strlen(ref);
    const char* hash = memchr(ref, '#', ref_len);
    if (hash != NULL) {
        ref_len = (size_t)(hash - ref);
    }
    if (has_bad_url_char(ref, ref_len)) {
        return MOS_NET_URL_RESOLVE_BAD;
    }

    char raw[MOS_NET_FETCH_URL_MAX];
    size_t n = 0;
    raw[0] = '\0';
    size_t colon = 0;
    ref_scheme_t kind = reference_scheme(ref, ref_len, &colon);
    if (kind == REF_SCHEME_BAD) {
        return MOS_NET_URL_RESOLVE_BAD;
    }
    if (kind == REF_SCHEME_OTHER) {
        return MOS_NET_URL_RESOLVE_SCHEME;
    }
    if (kind == REF_SCHEME_HTTP || kind == REF_SCHEME_HTTPS) {
        const char* scheme = kind == REF_SCHEME_HTTP ? "http" : "https";
        if (!append_str(raw, sizeof(raw), &n, scheme) ||
            !append_n(raw, sizeof(raw), &n, ":", 1) ||
            !append_n(raw, sizeof(raw), &n, ref + colon + 1, ref_len - colon - 1)) {
            return MOS_NET_URL_RESOLVE_BAD;
        }
    } else {
        if (base == NULL) {
            return MOS_NET_URL_RESOLVE_BAD;
        }
        mos_net_url_t base_url;
        if (!mos_net_url_parse(base, &base_url)) {
            return MOS_NET_URL_RESOLVE_BAD;
        }
        const char* scheme = base_url.https ? "https" : "http";
        if (!append_str(raw, sizeof(raw), &n, scheme)) {
            return MOS_NET_URL_RESOLVE_BAD;
        }
        if (ref_len >= 2 && ref[0] == '/' && ref[1] == '/') {
            /* Protocol-relative: inherit only the scheme, not the authority. */
            if (!append_n(raw, sizeof(raw), &n, ":", 1) ||
                !append_n(raw, sizeof(raw), &n, ref, ref_len)) {
                return MOS_NET_URL_RESOLVE_BAD;
            }
        } else {
            if (!append_str(raw, sizeof(raw), &n, "://")) {
                return MOS_NET_URL_RESOLVE_BAD;
            }
            if (strchr(base_url.host, ':') != NULL) {
                if (!append_str(raw, sizeof(raw), &n, "[") ||
                    !append_str(raw, sizeof(raw), &n, base_url.host) ||
                    !append_str(raw, sizeof(raw), &n, "]")) {
                    return MOS_NET_URL_RESOLVE_BAD;
                }
            } else if (!append_str(raw, sizeof(raw), &n, base_url.host)) {
                return MOS_NET_URL_RESOLVE_BAD;
            }
            uint16_t default_port = base_url.https ? 443 : 80;
            if (base_url.port != default_port) {
                char port[8];
                snprintf(port, sizeof(port), ":%u", (unsigned)base_url.port);
                if (!append_str(raw, sizeof(raw), &n, port)) {
                    return MOS_NET_URL_RESOLVE_BAD;
                }
            }
            if (ref_len == 0) {
                if (!append_str(raw, sizeof(raw), &n, base_url.path)) {
                    return MOS_NET_URL_RESOLVE_BAD;
                }
            } else if (ref[0] == '/') {
                if (!append_n(raw, sizeof(raw), &n, ref, ref_len)) {
                    return MOS_NET_URL_RESOLVE_BAD;
                }
            } else if (ref[0] == '?') {
                size_t base_len = strlen(base_url.path);
                const char* q = strchr(base_url.path, '?');
                if (q != NULL) {
                    base_len = (size_t)(q - base_url.path);
                }
                if (!append_n(raw, sizeof(raw), &n, base_url.path, base_len) ||
                    !append_n(raw, sizeof(raw), &n, ref, ref_len)) {
                    return MOS_NET_URL_RESOLVE_BAD;
                }
            } else {
                size_t path_len = strlen(base_url.path);
                const char* q = strchr(base_url.path, '?');
                if (q != NULL) {
                    path_len = (size_t)(q - base_url.path);
                }
                size_t slash = path_len;
                while (slash > 0) {
                    --slash;
                    if (base_url.path[slash] == '/') {
                        break;
                    }
                }
                if (!append_n(raw, sizeof(raw), &n, base_url.path, slash + 1) ||
                    !append_n(raw, sizeof(raw), &n, ref, ref_len)) {
                    return MOS_NET_URL_RESOLVE_BAD;
                }
            }
        }
    }
    if (!normalize_url_path(raw, sizeof(raw))) {
        return MOS_NET_URL_RESOLVE_BAD;
    }
    mos_net_url_t parsed;
    if (!mos_net_url_parse(raw, &parsed)) {
        return MOS_NET_URL_RESOLVE_BAD;
    }
    size_t used = 0;
    out[0] = '\0';
    const char* scheme = parsed.https ? "https" : "http";
    if (!append_str(out, cap, &used, scheme) || !append_str(out, cap, &used, "://")) {
        out[0] = '\0';
        return MOS_NET_URL_RESOLVE_BAD;
    }
    if (strchr(parsed.host, ':') != NULL) {
        if (!append_str(out, cap, &used, "[") || !append_str(out, cap, &used, parsed.host) ||
            !append_str(out, cap, &used, "]")) {
            out[0] = '\0';
            return MOS_NET_URL_RESOLVE_BAD;
        }
    } else if (!append_str(out, cap, &used, parsed.host)) {
        out[0] = '\0';
        return MOS_NET_URL_RESOLVE_BAD;
    }
    uint16_t default_port = parsed.https ? 443 : 80;
    if (parsed.port != default_port) {
        char port[8];
        snprintf(port, sizeof(port), ":%u", (unsigned)parsed.port);
        if (!append_str(out, cap, &used, port)) {
            out[0] = '\0';
            return MOS_NET_URL_RESOLVE_BAD;
        }
    }
    if (!append_str(out, cap, &used, parsed.path)) {
        out[0] = '\0';
        return MOS_NET_URL_RESOLVE_BAD;
    }
    return MOS_NET_URL_RESOLVE_OK;
}

/* ------------------------------------------------------------------------- */
/* Content-Type / Content-Encoding / status                                  */
/* ------------------------------------------------------------------------- */

static bool header_value_ok(const char* value, size_t* out_len) {
    if (value == NULL) {
        *out_len = 0;
        return false;
    }
    size_t len = 0;
    while (value[len] != '\0') {
        if (++len >= 256) {
            return false;
        }
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)value[i];
        if (c < 0x20 && c != '\t') {
            return false;
        }
        if (c == 0x7F) {
            return false;
        }
    }
    *out_len = len;
    return true;
}

static void trim_value(const char* value, size_t* len, size_t* start) {
    size_t a = 0;
    size_t b = *len;
    while (a < b && (value[a] == ' ' || value[a] == '\t')) {
        ++a;
    }
    while (b > a && (value[b - 1] == ' ' || value[b - 1] == '\t')) {
        --b;
    }
    *start = a;
    *len = b - a;
}

mos_net_content_t mos_net_content_type_classify(const char* value) {
    size_t len = 0;
    if (value == NULL) {
        return MOS_NET_CONTENT_NONE;
    }
    if (!header_value_ok(value, &len)) {
        return MOS_NET_CONTENT_UNSUPPORTED;
    }
    if (len == 0) {
        return MOS_NET_CONTENT_NONE;
    }
    size_t start = 0;
    trim_value(value, &len, &start);
    if (len == 0) {
        return MOS_NET_CONTENT_NONE;
    }
    const char* media = value + start;
    size_t media_len = 0;
    while (media_len < len && media[media_len] != ';') {
        ++media_len;
    }
    while (media_len > 0 && (media[media_len - 1] == ' ' || media[media_len - 1] == '\t')) {
        --media_len;
    }
    if (ci_equal_len(media, media_len, "text/html")) {
        return MOS_NET_CONTENT_HTML;
    }
    if (ci_equal_len(media, media_len, "application/xhtml+xml")) {
        return MOS_NET_CONTENT_XHTML;
    }
    if (ci_equal_len(media, media_len, "text/plain")) {
        return MOS_NET_CONTENT_TEXT;
    }
    return MOS_NET_CONTENT_UNSUPPORTED;
}

const char* mos_net_content_str(mos_net_content_t content) {
    switch (content) {
        case MOS_NET_CONTENT_NONE:
            return "none";
        case MOS_NET_CONTENT_HTML:
            return "html";
        case MOS_NET_CONTENT_XHTML:
            return "xhtml";
        case MOS_NET_CONTENT_TEXT:
            return "text";
        case MOS_NET_CONTENT_UNSUPPORTED:
            return "unsupported";
    }
    return "unknown";
}

bool mos_net_content_encoding_identity(const char* value) {
    size_t len = 0;
    if (value == NULL) {
        return true;
    }
    if (!header_value_ok(value, &len)) {
        return false;
    }
    if (len == 0) {
        return true;
    }
    size_t start = 0;
    trim_value(value, &len, &start);
    if (len == 0) {
        return true;
    }
    return ci_equal_len(value + start, len, "identity");
}

bool mos_net_redirect_status(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 ||
           status == 308;
}

mos_net_err_t mos_net_http_status_error(int status) {
    if (status >= 200 && status <= 299) {
        return MOS_NET_OK;
    }
    if (status == 401 || status == 403) {
        return MOS_NET_ERR_AUTH;
    }
    return MOS_NET_ERR_HTTP;
}
