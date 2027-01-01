/* Session-only cookie jar parsing/matching for the Web fetch path (P2-11a).
 * Pure C, no allocation, no ESP-IDF: compiled on the host by host_test/. */
#include <ctype.h>
#include <stdint.h>
#include <string.h>

#include "mos_net_cookie.h"

#define MOS_NET_COOKIE_DAYS_MAX (400u * 365u * 86400u)

static bool is_ows(char c) { return c == ' ' || c == '\t'; }

static void trim_span(const char** text, size_t* len) {
    const char* p = *text;
    size_t n = *len;
    while (n > 0 && is_ows(p[0])) {
        ++p;
        --n;
    }
    while (n > 0 && is_ows(p[n - 1])) {
        --n;
    }
    *text = p;
    *len = n;
}

static bool ci_equal(const char* text, size_t len, const char* lower) {
    size_t want = strlen(lower);
    if (len != want) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        char c = text[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != lower[i]) {
            return false;
        }
    }
    return true;
}

static bool is_tchar(unsigned char c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
        return true;
    }
    return strchr("!#$%&'*+-.^_`|~", (int)c) != NULL;
}

static bool valid_name(const char* name, size_t len) {
    if (len == 0 || len >= MOS_NET_COOKIE_NAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        if (!is_tchar((unsigned char)name[i])) {
            return false;
        }
    }
    return true;
}

static bool valid_value(const char* value, size_t len) {
    if (len >= MOS_NET_COOKIE_VALUE_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)value[i];
        if (c < 0x20 || c >= 0x7F || c == ';') {
            return false;
        }
    }
    return true;
}

static bool valid_domain_label(const char* domain, size_t len) {
    if (len == 0 || len >= MOS_NET_COOKIE_DOMAIN_MAX || domain[0] == '.' ||
        domain[len - 1] == '.') {
        return false;
    }
    bool has_dot = false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)domain[i];
        if (c == '.') {
            if (i + 1 < len && domain[i + 1] == '.') {
                return false;
            }
            has_dot = true;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    return has_dot;
}

static bool lower_copy(const char* src, size_t len, char* out, size_t cap) {
    if (len == 0 || len >= cap) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        if (c < 0x21 || c >= 0x7F) {
            return false;
        }
        out[i] = (char)c;
    }
    out[len] = '\0';
    return true;
}

static bool host_is_ipv4(const char* host) {
    const char* p = host;
    for (int part = 0; part < 4; ++part) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        unsigned value = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            value = value * 10u + (unsigned)(*p - '0');
            if (value > 255u || ++digits > 3) {
                return false;
            }
            ++p;
        }
        if (part < 3) {
            if (*p != '.') {
                return false;
            }
            ++p;
        }
    }
    return *p == '\0';
}

static bool host_is_ip(const char* host) {
    return strchr(host, ':') != NULL || host_is_ipv4(host);
}

static bool host_matches_domain(const char* host, size_t host_len, const char* domain,
                                size_t domain_len) {
    if (host_len == domain_len) {
        return memcmp(host, domain, host_len) == 0;
    }
    if (host_len < domain_len + 1) {
        return false;
    }
    size_t offset = host_len - domain_len;
    return host[offset - 1] == '.' && memcmp(host + offset, domain, domain_len) == 0;
}

static bool default_path(const char* request_path, char* out, size_t cap, size_t* out_len) {
    size_t len = 0;
    while (request_path[len] != '\0' && request_path[len] != '?') {
        ++len;
    }
    if (len == 0 || request_path[0] != '/') {
        if (cap < 2) {
            return false;
        }
        out[0] = '/';
        out[1] = '\0';
        *out_len = 1;
        return true;
    }
    size_t slash = len;
    while (slash > 0) {
        --slash;
        if (request_path[slash] == '/') {
            break;
        }
    }
    if (slash == 0) {
        if (cap < 2) {
            return false;
        }
        out[0] = '/';
        out[1] = '\0';
        *out_len = 1;
        return true;
    }
    if (slash + 1 > cap) {
        return false;
    }
    memcpy(out, request_path, slash);
    out[slash] = '\0';
    *out_len = slash;
    return true;
}

static bool parse_int64(const char* text, size_t len, int64_t* out) {
    if (len == 0) {
        return false;
    }
    size_t i = 0;
    bool negative = false;
    if (text[0] == '-') {
        negative = true;
        ++i;
    }
    if (i == len) {
        return false;
    }
    uint64_t value = 0;
    for (; i < len; ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        if (value > 1000000000000000ull / 10ull) {
            return false;
        }
        value = value * 10u + (uint64_t)(text[i] - '0');
    }
    if (negative) {
        *out = -(int64_t)value;
    } else {
        *out = (int64_t)value;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* HTTP dates (IMF-fixdate, RFC 850-style with dashes, asctime)               */
/* ------------------------------------------------------------------------- */

static int month_from_name(const char* text, size_t len) {
    static const char* const names[12] = {"jan", "feb", "mar", "apr", "may", "jun",
                                          "jul", "aug", "sep", "oct", "nov", "dec"};
    if (len != 3) {
        return 0;
    }
    for (int i = 0; i < 12; ++i) {
        if (ci_equal(text, 3, names[i])) {
            return i + 1;
        }
    }
    return 0;
}

static bool read_number(const char** p, const char* end, int min_digits, int max_digits,
                        int* out) {
    const char* s = *p;
    if (s >= end || *s < '0' || *s > '9') {
        return false;
    }
    int value = 0;
    int digits = 0;
    while (s < end && *s >= '0' && *s <= '9') {
        if (digits >= max_digits) {
            return false;
        }
        value = value * 10 + (*s - '0');
        ++digits;
        ++s;
    }
    if (digits < min_digits) {
        return false;
    }
    *p = s;
    *out = value;
    return true;
}

static void skip_spaces(const char** p, const char* end) {
    while (*p < end && is_ows(**p)) {
        ++*p;
    }
}

static bool read_month(const char** p, const char* end, int* month) {
    if ((size_t)(end - *p) < 3) {
        return false;
    }
    int m = month_from_name(*p, 3);
    if (m == 0) {
        return false;
    }
    *p += 3;
    if (*p < end && isalpha((unsigned char)**p)) {
        return false;
    }
    *month = m;
    return true;
}

static bool read_time(const char** p, const char* end, int* hour, int* minute, int* second) {
    if (!read_number(p, end, 1, 2, hour) || *p >= end || **p != ':') {
        return false;
    }
    ++*p;
    if (!read_number(p, end, 1, 2, minute) || *p >= end || **p != ':') {
        return false;
    }
    ++*p;
    return read_number(p, end, 1, 2, second);
}

static bool is_leap_year(int year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

static int days_in_month(int year, int month) {
    static const int days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2 && is_leap_year(year)) {
        return 29;
    }
    return days[month - 1];
}

/* Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm). */
static int64_t days_from_civil(int year, int month, int day) {
    int y = year - (month <= 2 ? 1 : 0);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1);
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

bool mos_net_cookie_parse_http_date(const char* text, int64_t* unix_seconds) {
    if (text == NULL || unix_seconds == NULL) {
        return false;
    }
    char buffer[80];
    size_t i = 0;
    while (text[i] != '\0' && i + 1 < sizeof(buffer)) {
        buffer[i] = text[i];
        ++i;
    }
    if (text[i] != '\0') {
        return false;
    }
    const char* p = buffer;
    const char* end = buffer + i;
    skip_spaces(&p, end);
    while (end > p && is_ows(end[-1])) {
        --end;
    }
    if (p >= end) {
        return false;
    }
    /* Optional weekday token ("Mon" or "Monday,"). */
    if (isalpha((unsigned char)*p)) {
        while (p < end && *p != ',' && !is_ows(*p)) {
            ++p;
        }
        while (p < end && (*p == ',' || is_ows(*p))) {
            ++p;
        }
    }
    if (p >= end) {
        return false;
    }
    int day = 0, month = 0, year = 0, hour = 0, minute = 0, second = 0;
    if (*p >= '0' && *p <= '9') {
        if (!read_number(&p, end, 1, 2, &day)) {
            return false;
        }
        if (p >= end || !(*p == ' ' || *p == '\t' || *p == '-')) {
            return false;
        }
        ++p;
        skip_spaces(&p, end);
        if (!read_month(&p, end, &month)) {
            return false;
        }
        if (p >= end || !(*p == ' ' || *p == '\t' || *p == '-')) {
            return false;
        }
        ++p;
        skip_spaces(&p, end);
        if (!read_number(&p, end, 2, 4, &year)) {
            return false;
        }
        skip_spaces(&p, end);
        if (!read_time(&p, end, &hour, &minute, &second)) {
            return false;
        }
    } else {
        if (!read_month(&p, end, &month)) {
            return false;
        }
        if (p >= end || !is_ows(*p)) {
            return false;
        }
        skip_spaces(&p, end);
        if (!read_number(&p, end, 1, 2, &day)) {
            return false;
        }
        if (p >= end || !is_ows(*p)) {
            return false;
        }
        skip_spaces(&p, end);
        if (!read_time(&p, end, &hour, &minute, &second)) {
            return false;
        }
        if (p >= end || !is_ows(*p)) {
            return false;
        }
        skip_spaces(&p, end);
        if (!read_number(&p, end, 4, 4, &year)) {
            return false;
        }
    }
    skip_spaces(&p, end);
    if (p < end) {
        if ((end - p) != 3 || !(ci_equal(p, 3, "gmt") || ci_equal(p, 3, "utc"))) {
            return false;
        }
        p = end;
    }
    /* A two-digit year follows the RFC 6265 mapping. */
    if (year < 100) {
        year += year >= 70 ? 1900 : 2000;
    }
    if (year < 1601 || year > 9999 || month < 1 || month > 12 || day < 1 ||
        day > days_in_month(year, month) || hour > 23 || minute > 59 || second > 60) {
        return false;
    }
    int64_t days = days_from_civil(year, month, day);
    *unix_seconds = days * 86400 + hour * 3600 + minute * 60 + second;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Jar operations                                                             */
/* ------------------------------------------------------------------------- */

static size_t cookie_bytes(const mos_net_cookie_t* cookie) {
    return (size_t)cookie->name_len + cookie->value_len + cookie->domain_len + cookie->path_len;
}

static size_t store_bytes(const mos_net_cookie_jar_t* jar) {
    size_t total = 0;
    for (size_t i = 0; i < jar->count; ++i) {
        total += cookie_bytes(&jar->items[i]);
    }
    return total;
}

static void remove_item(mos_net_cookie_jar_t* jar, size_t index) {
    if (index >= jar->count) {
        return;
    }
    for (size_t i = index + 1; i < jar->count; ++i) {
        jar->items[i - 1] = jar->items[i];
    }
    --jar->count;
    memset(&jar->items[jar->count], 0, sizeof(jar->items[jar->count]));
}

void mos_net_cookie_jar_clear(mos_net_cookie_jar_t* jar) {
    if (jar != NULL) {
        memset(jar, 0, sizeof(*jar));
    }
}

static bool cookie_expired(const mos_net_cookie_t* cookie, uint64_t now_ms) {
    return cookie->expires_ms != 0 && cookie->expires_ms <= now_ms;
}

static bool same_identity(const mos_net_cookie_t* cookie, const char* name, size_t name_len,
                          const char* domain, size_t domain_len, const char* path,
                          size_t path_len) {
    return cookie->name_len == name_len && cookie->domain_len == domain_len &&
           cookie->path_len == path_len && memcmp(cookie->name, name, name_len) == 0 &&
           memcmp(cookie->domain, domain, domain_len) == 0 &&
           memcmp(cookie->path, path, path_len) == 0;
}

static bool cookie_matches(const mos_net_cookie_t* cookie, const char* host,
                           size_t host_len, bool secure, const char* path, size_t path_len) {
    if (cookie->secure && !secure) {
        return false;
    }
    if (cookie->host_only) {
        if (host_len != cookie->domain_len || memcmp(host, cookie->domain, host_len) != 0) {
            return false;
        }
    } else if (!host_matches_domain(host, host_len, cookie->domain, cookie->domain_len)) {
        return false;
    }
    if (path_len < cookie->path_len) {
        return false;
    }
    if (memcmp(path, cookie->path, cookie->path_len) != 0) {
        return false;
    }
    return path_len == cookie->path_len || path[cookie->path_len] == '/' ||
           cookie->path[cookie->path_len - 1] == '/';
}

bool mos_net_cookie_ingest(mos_net_cookie_jar_t* jar, const char* request_host,
                           bool request_secure, const char* request_path,
                           const char* set_cookie, uint64_t now_ms, int64_t wall_now_s) {
    if (jar == NULL || request_host == NULL || request_path == NULL || set_cookie == NULL) {
        return false;
    }
    size_t header_len = strlen(set_cookie);
    if (header_len == 0 || header_len > MOS_NET_COOKIE_HEADER_INPUT_MAX) {
        return false;
    }
    for (size_t i = 0; i < header_len; ++i) {
        unsigned char c = (unsigned char)set_cookie[i];
        if ((c < 0x20 && c != '\t') || c == 0x7F) {
            return false;
        }
    }

    char host[MOS_NET_COOKIE_DOMAIN_MAX];
    size_t host_len = 0;
    if (!lower_copy(request_host, strlen(request_host), host, sizeof(host))) {
        return false;
    }
    while (host_len < sizeof(host) && host[host_len] != '\0') {
        ++host_len;
    }

    const char* end = set_cookie + header_len;
    const char* semi = memchr(set_cookie, ';', header_len);
    const char* pair_end = semi != NULL ? semi : end;
    const char* eq = memchr(set_cookie, '=', (size_t)(pair_end - set_cookie));
    if (eq == NULL) {
        return false;
    }
    const char* name = set_cookie;
    size_t name_len = (size_t)(eq - set_cookie);
    trim_span(&name, &name_len);
    if (!valid_name(name, name_len)) {
        return false;
    }
    const char* value = eq + 1;
    size_t value_len = (size_t)(pair_end - value);
    trim_span(&value, &value_len);
    if (!valid_value(value, value_len)) {
        return false;
    }

    bool has_domain = false;
    char domain[MOS_NET_COOKIE_DOMAIN_MAX];
    size_t domain_len = 0;
    bool has_path = false;
    char path[MOS_NET_COOKIE_PATH_MAX];
    size_t path_len = 0;
    bool secure_attr = false;
    bool has_max_age = false;
    int64_t max_age = 0;
    bool has_expires = false;
    int64_t expires_unix = 0;

    const char* p = semi != NULL ? semi + 1 : end;
    while (p < end) {
        const char* next = memchr(p, ';', (size_t)(end - p));
        const char* attr_end = next != NULL ? next : end;
        const char* a = p;
        size_t a_len = (size_t)(attr_end - p);
        trim_span(&a, &a_len);
        if (a_len > 0) {
            const char* a_eq = memchr(a, '=', a_len);
            const char* a_name = a;
            size_t a_name_len = a_eq != NULL ? (size_t)(a_eq - a) : a_len;
            trim_span(&a_name, &a_name_len);
            const char* a_val = a_eq != NULL ? a_eq + 1 : NULL;
            size_t a_val_len = a_eq != NULL ? (size_t)(attr_end - (a_eq + 1)) : 0;
            if (a_eq != NULL) {
                trim_span(&a_val, &a_val_len);
            }
            if (ci_equal(a_name, a_name_len, "secure")) {
                secure_attr = true;
            } else if (ci_equal(a_name, a_name_len, "httponly") ||
                       ci_equal(a_name, a_name_len, "samesite")) {
                /* Accepted and ignored: no script or cross-site context here. */
            } else if (ci_equal(a_name, a_name_len, "domain")) {
                if (a_eq != NULL) {
                    const char* d = a_val;
                    size_t d_len = a_val_len;
                    if (d_len > 0 && d[0] == '.') {
                        ++d;
                        --d_len;
                    }
                    char lowered[MOS_NET_COOKIE_DOMAIN_MAX];
                    if (!lower_copy(d, d_len, lowered, sizeof(lowered))) {
                        return false;
                    }
                    if (!valid_domain_label(lowered, d_len)) {
                        return false;
                    }
                    if (host_is_ip(host)) {
                        return false;
                    }
                    if (!host_matches_domain(host, host_len, lowered, d_len)) {
                        return false;
                    }
                    memcpy(domain, lowered, d_len);
                    domain[d_len] = '\0';
                    domain_len = d_len;
                    has_domain = true;
                }
            } else if (ci_equal(a_name, a_name_len, "path")) {
                if (a_eq != NULL && a_val_len > 0 && a_val_len < MOS_NET_COOKIE_PATH_MAX &&
                    a_val[0] == '/') {
                    bool ok = true;
                    for (size_t i = 0; i < a_val_len; ++i) {
                        unsigned char c = (unsigned char)a_val[i];
                        if (c < 0x20 || c == 0x7F || c == '?' || c == '#' || c == ';') {
                            ok = false;
                            break;
                        }
                    }
                    if (ok) {
                        memcpy(path, a_val, a_val_len);
                        path[a_val_len] = '\0';
                        path_len = a_val_len;
                        has_path = true;
                    }
                }
            } else if (ci_equal(a_name, a_name_len, "max-age")) {
                if (a_eq != NULL) {
                    int64_t parsed = 0;
                    if (parse_int64(a_val, a_val_len, &parsed)) {
                        has_max_age = true;
                        max_age = parsed;
                    }
                }
            } else if (ci_equal(a_name, a_name_len, "expires")) {
                if (a_eq != NULL && a_val_len < 72) {
                    char text[80];
                    memcpy(text, a_val, a_val_len);
                    text[a_val_len] = '\0';
                    int64_t parsed = 0;
                    if (mos_net_cookie_parse_http_date(text, &parsed)) {
                        has_expires = true;
                        expires_unix = parsed;
                    }
                }
            }
        }
        if (next == NULL) {
            break;
        }
        p = next + 1;
    }

    if (secure_attr && !request_secure) {
        return false;
    }
    bool host_prefix = name_len >= 7 && memcmp(name, "__Host-", 7) == 0;
    bool secure_prefix = name_len >= 9 && memcmp(name, "__Secure-", 9) == 0;
    if (secure_prefix && !secure_attr) {
        return false;
    }
    if (host_prefix && (!secure_attr || has_domain)) {
        return false;
    }

    if (!has_domain) {
        memcpy(domain, host, host_len);
        domain[host_len] = '\0';
        domain_len = host_len;
    }

    if (has_path) {
        /* path was validated and copied above */
    } else if (!default_path(request_path, path, sizeof(path), &path_len)) {
        return false;
    }
    if (host_prefix && !(path_len == 1 && path[0] == '/')) {
        return false;
    }

    bool expired = false;
    uint64_t expires_ms = 0;
    if (has_max_age) {
        if (max_age <= 0) {
            expired = true;
        } else {
            uint64_t seconds = (uint64_t)max_age;
            if (seconds > MOS_NET_COOKIE_DAYS_MAX) {
                seconds = MOS_NET_COOKIE_DAYS_MAX;
            }
            if (seconds > (UINT64_MAX - now_ms) / 1000u) {
                expires_ms = UINT64_MAX;
            } else {
                expires_ms = now_ms + seconds * 1000u;
            }
        }
    } else if (has_expires) {
        if (wall_now_s > 0) {
            int64_t delta = expires_unix - wall_now_s;
            if (delta <= 0) {
                expired = true;
            } else {
                uint64_t seconds = (uint64_t)delta;
                if (seconds > MOS_NET_COOKIE_DAYS_MAX) {
                    seconds = MOS_NET_COOKIE_DAYS_MAX;
                }
                if (seconds > (UINT64_MAX - now_ms) / 1000u) {
                    expires_ms = UINT64_MAX;
                } else {
                    expires_ms = now_ms + seconds * 1000u;
                }
            }
        }
        /* Without a wall clock an Expires= cookie is kept for the session. */
    }

    for (size_t i = 0; i < jar->count; ++i) {
        if (same_identity(&jar->items[i], name, name_len, domain, domain_len, path,
                          path_len)) {
            remove_item(jar, i);
            break;
        }
    }
    if (expired) {
        return true;
    }

    size_t new_bytes = name_len + value_len + domain_len + path_len;
    if (new_bytes > MOS_NET_COOKIE_STORE_MAX) {
        return false;
    }
    while (jar->count >= MOS_NET_COOKIE_MAX ||
           store_bytes(jar) + new_bytes > MOS_NET_COOKIE_STORE_MAX) {
        if (jar->count == 0) {
            return false;
        }
        size_t oldest = 0;
        for (size_t i = 1; i < jar->count; ++i) {
            if (jar->items[i].created_seq < jar->items[oldest].created_seq) {
                oldest = i;
            }
        }
        remove_item(jar, oldest);
    }

    mos_net_cookie_t* cookie = &jar->items[jar->count++];
    memset(cookie, 0, sizeof(*cookie));
    memcpy(cookie->name, name, name_len);
    cookie->name[name_len] = '\0';
    cookie->name_len = (uint16_t)name_len;
    memcpy(cookie->value, value, value_len);
    cookie->value[value_len] = '\0';
    cookie->value_len = (uint16_t)value_len;
    memcpy(cookie->domain, domain, domain_len);
    cookie->domain[domain_len] = '\0';
    cookie->domain_len = (uint16_t)domain_len;
    memcpy(cookie->path, path, path_len);
    cookie->path[path_len] = '\0';
    cookie->path_len = (uint16_t)path_len;
    cookie->expires_ms = expires_ms;
    cookie->created_seq = jar->next_seq++;
    cookie->host_only = !has_domain;
    cookie->secure = secure_attr;
    return true;
}

size_t mos_net_cookie_header(mos_net_cookie_jar_t* jar, const char* request_host,
                             bool request_secure, const char* request_path,
                             uint64_t now_ms, char* out, size_t cap) {
    if (out == NULL || cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (jar == NULL || request_host == NULL || request_path == NULL) {
        return 0;
    }
    /* Drop expired entries so they do not occupy storage forever. */
    for (size_t i = 0; i < jar->count;) {
        if (cookie_expired(&jar->items[i], now_ms)) {
            remove_item(jar, i);
        } else {
            ++i;
        }
    }
    size_t path_len = 0;
    while (request_path[path_len] != '\0' && request_path[path_len] != '?') {
        ++path_len;
    }
    char host[MOS_NET_COOKIE_DOMAIN_MAX];
    if (!lower_copy(request_host, strlen(request_host), host, sizeof(host))) {
        return 0;
    }
    size_t host_len = 0;
    while (host[host_len] != '\0') {
        ++host_len;
    }

    size_t order[MOS_NET_COOKIE_MAX];
    size_t order_count = 0;
    for (size_t i = 0; i < jar->count; ++i) {
        const mos_net_cookie_t* cookie = &jar->items[i];
        if (!cookie_matches(cookie, host, host_len, request_secure, request_path,
                            path_len)) {
            continue;
        }
        /* Insertion sort: longer path first, then oldest first. */
        size_t at = order_count;
        while (at > 0) {
            const mos_net_cookie_t* prev = &jar->items[order[at - 1]];
            if (prev->path_len > cookie->path_len ||
                (prev->path_len == cookie->path_len &&
                 prev->created_seq <= cookie->created_seq)) {
                break;
            }
            order[at] = order[at - 1];
            --at;
        }
        order[at] = i;
        ++order_count;
    }

    size_t used = 0;
    for (size_t k = 0; k < order_count; ++k) {
        const mos_net_cookie_t* cookie = &jar->items[order[k]];
        size_t need = (size_t)cookie->name_len + 1u + cookie->value_len +
                      (used == 0 ? 0u : 2u);
        if (used + need >= cap) {
            continue; /* skip a cookie that does not fit; never split it */
        }
        if (used != 0) {
            out[used++] = ';';
            out[used++] = ' ';
        }
        memcpy(out + used, cookie->name, cookie->name_len);
        used += cookie->name_len;
        out[used++] = '=';
        memcpy(out + used, cookie->value, cookie->value_len);
        used += cookie->value_len;
        out[used] = '\0';
    }
    return used;
}
