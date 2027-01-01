/* Pure parsing for the Wi-Fi app updater; see mos_update_core.h. */
#include "mos_update_core.h"

#include <stdio.h>
#include <string.h>

static void set_err(char* err, size_t errlen, const char* text) {
    if (err != NULL && errlen > 0) {
        snprintf(err, errlen, "%s", text);
    }
}

static bool id_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
           c == '-';
}

static bool valid_id(const char* s) {
    const size_t n = strlen(s);
    if (n == 0 || n >= sizeof(((mos_update_entry_t*)0)->id) || s[0] == '.') {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        if (!id_char(s[i])) {
            return false;
        }
    }
    return strstr(s, "..") == NULL;
}

static bool valid_version(const char* s) {
    const size_t n = strlen(s);
    if (n == 0 || n >= sizeof(((mos_update_entry_t*)0)->version)) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        const char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              c == '.' || c == '+' || c == '-')) {
            return false;
        }
    }
    return true;
}

static bool valid_sha(const char* s) {
    if (strlen(s) != 64) {
        return false;
    }
    for (int i = 0; i < 64; ++i) {
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) {
            return false;
        }
    }
    return true;
}

/* Copies the next space-separated field of line[0..n) into out. */
static bool next_field(const char** p, const char* end, char* out, size_t cap) {
    while (*p < end && **p == ' ') {
        ++*p;
    }
    const char* start = *p;
    while (*p < end && **p != ' ') {
        ++*p;
    }
    const size_t len = (size_t)(*p - start);
    if (len == 0 || len >= cap) {
        return false;
    }
    memcpy(out, start, len);
    out[len] = '\0';
    return true;
}

int mos_update_parse_index(const char* text, size_t len, mos_update_entry_t* out, int cap,
                           char* err, size_t errlen) {
    if (text == NULL || out == NULL || cap <= 0) {
        set_err(err, errlen, "no buffer");
        return -1;
    }
    if (len > MOS_UPDATE_INDEX_MAX) {
        set_err(err, errlen, "app list is too large");
        return -1;
    }
    const char* p = text;
    const char* end = text + len;
    bool header = false;
    int count = 0;
    while (p < end) {
        const char* line = p;
        while (p < end && *p != '\n') {
            ++p;
        }
        const char* line_end = p;
        if (p < end) {
            ++p;
        }
        if (line_end > line && line_end[-1] == '\r') {
            --line_end;
        }
        if (line_end == line) {
            continue;
        }
        if (!header) {
            static const char k_header[] = "mos-apps 1";
            if ((size_t)(line_end - line) != sizeof(k_header) - 1 ||
                memcmp(line, k_header, sizeof(k_header) - 1) != 0) {
                set_err(err, errlen, "not an mOS app list");
                return -1;
            }
            header = true;
            continue;
        }
        if (count >= cap) {
            set_err(err, errlen, "too many apps in the list");
            return -1;
        }
        mos_update_entry_t* e = &out[count];
        memset(e, 0, sizeof(*e));
        char size_text[16];
        const char* q = line;
        if (!next_field(&q, line_end, e->id, sizeof(e->id)) ||
            !next_field(&q, line_end, e->version, sizeof(e->version)) ||
            !next_field(&q, line_end, size_text, sizeof(size_text)) ||
            !next_field(&q, line_end, e->sha256, sizeof(e->sha256)) ||
            !next_field(&q, line_end, e->file, sizeof(e->file))) {
            set_err(err, errlen, "malformed app list line");
            return -1;
        }
        while (q < line_end && *q == ' ') {
            ++q;
        }
        if (q != line_end) {
            set_err(err, errlen, "extra fields in app list line");
            return -1;
        }
        unsigned long size = 0;
        for (const char* s = size_text; *s; ++s) {
            if (*s < '0' || *s > '9' || size > MOS_UPDATE_MAX_PACKAGE) {
                set_err(err, errlen, "bad package size");
                return -1;
            }
            size = size * 10u + (unsigned long)(*s - '0');
        }
        char expect_file[64];
        snprintf(expect_file, sizeof(expect_file), "%s.mospkg", e->id);
        if (!valid_id(e->id) || !valid_version(e->version) || !valid_sha(e->sha256) ||
            size == 0 || size > MOS_UPDATE_MAX_PACKAGE || strcmp(e->file, expect_file) != 0) {
            set_err(err, errlen, "invalid app list entry");
            return -1;
        }
        for (int i = 0; i < count; ++i) {
            if (strcmp(out[i].id, e->id) == 0) {
                set_err(err, errlen, "app listed twice");
                return -1;
            }
        }
        e->size = (uint32_t)size;
        ++count;
    }
    if (!header) {
        set_err(err, errlen, "empty app list");
        return -1;
    }
    return count;
}

static bool valid_tag(const char* s) {
    if (s[0] == '\0') {
        return false;
    }
    for (; *s; ++s) {
        const char c = *s;
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              c == '.' || c == '_' || c == '-' || c == '+')) {
            return false;
        }
    }
    return true;
}

int mos_update_parse_firmware(const char* text, size_t len, mos_update_firmware_t* out,
                              char* err, size_t errlen) {
    if (text == NULL || out == NULL || len > 1024) {
        set_err(err, errlen, "bad firmware list");
        return -1;
    }
    memset(out, 0, sizeof(*out));
    const char* p = text;
    const char* end = text + len;
    bool header = false;
    bool found = false;
    while (p < end) {
        const char* line = p;
        while (p < end && *p != '\n') {
            ++p;
        }
        const char* line_end = p;
        if (p < end) {
            ++p;
        }
        if (line_end > line && line_end[-1] == '\r') {
            --line_end;
        }
        if (line_end == line) {
            continue;
        }
        if (!header) {
            static const char k_header[] = "mos-firmware 1";
            if ((size_t)(line_end - line) != sizeof(k_header) - 1 ||
                memcmp(line, k_header, sizeof(k_header) - 1) != 0) {
                set_err(err, errlen, "not an mOS firmware list");
                return -1;
            }
            header = true;
            continue;
        }
        if (found) {
            set_err(err, errlen, "more than one firmware listed");
            return -1;
        }
        char size_text[16];
        const char* q = line;
        if (!next_field(&q, line_end, out->elf_sha256, sizeof(out->elf_sha256)) ||
            !next_field(&q, line_end, size_text, sizeof(size_text)) ||
            !next_field(&q, line_end, out->sha256, sizeof(out->sha256)) ||
            !next_field(&q, line_end, out->tag, sizeof(out->tag)) ||
            !next_field(&q, line_end, out->file, sizeof(out->file))) {
            set_err(err, errlen, "malformed firmware line");
            return -1;
        }
        while (q < line_end && *q == ' ') {
            ++q;
        }
        unsigned long size = 0;
        for (const char* s = size_text; *s; ++s) {
            if (*s < '0' || *s > '9' || size > MOS_UPDATE_FW_MAX) {
                set_err(err, errlen, "bad firmware size");
                return -1;
            }
            size = size * 10u + (unsigned long)(*s - '0');
        }
        char expect_file[32];
        snprintf(expect_file, sizeof(expect_file), "mos-wifi-%.12s.bin", out->elf_sha256);
        if (q != line_end || !valid_sha(out->elf_sha256) || !valid_sha(out->sha256) ||
            !valid_tag(out->tag) || size == 0 || size > MOS_UPDATE_FW_MAX ||
            strcmp(out->file, expect_file) != 0) {
            set_err(err, errlen, "invalid firmware entry");
            return -1;
        }
        out->size = (uint32_t)size;
        found = true;
    }
    if (!header) {
        set_err(err, errlen, "empty firmware list");
        return -1;
    }
    return found ? 1 : 0;
}

int mos_update_parse_discovery(const char* text, size_t len) {
    static const char k_prefix[] = "mos-update 1 ";
    const size_t n = sizeof(k_prefix) - 1;
    if (text == NULL || len <= n || len > n + 5 || memcmp(text, k_prefix, n) != 0) {
        return 0;
    }
    int port = 0;
    for (size_t i = n; i < len; ++i) {
        if (text[i] == '\n' || text[i] == '\r') {
            break;
        }
        if (text[i] < '0' || text[i] > '9') {
            return 0;
        }
        port = port * 10 + (text[i] - '0');
    }
    return port > 0 && port <= 65535 ? port : 0;
}
