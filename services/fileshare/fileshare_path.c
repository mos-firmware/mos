/* Pure path/JSON helpers for the file server (host-testable). */
#include "fileshare_path.h"

#include <stdio.h>
#include <string.h>

#define FS_COMPONENT_MAX 200

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int fs_url_decode(const char* in, char* out, size_t cap) {
    if (in == NULL || out == NULL || cap == 0) return -1;
    size_t o = 0;
    for (size_t i = 0; in[i] != '\0'; ++i) {
        char c = in[i];
        if (c == '+') {
            c = ' ';
        } else if (c == '%') {
            const int hi = hexval(in[i + 1]);
            const int lo = hexval(in[i + 2]);
            if (hi < 0 || lo < 0) return -1;
            c = (char)((hi << 4) | lo);
            i += 2;
        }
        if ((unsigned char)c < 0x20 || c == 0x7f) return -1;
        if (o + 1 >= cap) return -1;
        out[o++] = c;
    }
    out[o] = '\0';
    return 0;
}

bool fs_name_ok(const char* name) {
    if (name == NULL) return false;
    const size_t len = strlen(name);
    if (len == 0 || len > FS_COMPONENT_MAX) return false;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return false;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f) return false;
        if (c == '/' || c == '\\') return false;
    }
    return true;
}

int fs_resolve(const char* root, const char* in, char* out, size_t cap) {
    if (root == NULL || out == NULL || cap == 0) return -1;
    if (in == NULL || in[0] == '\0') in = "/";
    if (in[0] != '/') return -1;

    size_t o = strlen(root);
    if (o == 0 || o >= cap) return -1;
    memcpy(out, root, o);
    out[o] = '\0';

    const char* p = in;
    while (*p != '\0') {
        while (*p == '/') ++p;
        if (*p == '\0') break;
        const char* start = p;
        while (*p != '\0' && *p != '/') ++p;
        const size_t len = (size_t)(p - start);
        if (len == 0) continue;
        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') return -1;
        if (len > FS_COMPONENT_MAX) return -1;
        for (size_t i = 0; i < len; ++i) {
            const unsigned char c = (unsigned char)start[i];
            if (c < 0x20 || c == 0x7f) return -1;
        }
        /* root + "/" + component + NUL */
        if (o + 1 + len + 1 > cap) return -1;
        out[o++] = '/';
        memcpy(out + o, start, len);
        o += len;
        out[o] = '\0';
    }
    return 0;
}

int fs_json_escape(const char* in, char* out, size_t cap) {
    if (out == NULL || cap == 0) return -1;
    if (cap < 3) {
        out[0] = '\0';
        return 0;
    }
    size_t o = 0;
    out[o++] = '"';
    if (in != NULL) {
        for (size_t i = 0; in[i] != '\0'; ++i) {
            const unsigned char c = (unsigned char)in[i];
            char tmp[8];
            const char* piece = tmp;
            size_t n = 1;
            switch (c) {
                case '"':  piece = "\\\""; n = 2; break;
                case '\\': piece = "\\\\"; n = 2; break;
                case '\n': piece = "\\n"; n = 2; break;
                case '\r': piece = "\\r"; n = 2; break;
                case '\t': piece = "\\t"; n = 2; break;
                default:
                    if (c < 0x20) {
                        snprintf(tmp, sizeof(tmp), "\\u%04x", c);
                        n = strlen(tmp);
                    } else {
                        tmp[0] = (char)c;
                        n = 1;
                    }
                    break;
            }
            if (o + n + 2 > cap) break; /* keep room for the closing quote */
            memcpy(out + o, piece, n);
            o += n;
        }
    }
    out[o++] = '"';
    out[o] = '\0';
    return (int)o;
}

void fs_relative(const char* root, const char* full, char* out, size_t cap) {
    if (out == NULL || cap == 0) return;
    out[0] = '\0';
    if (full == NULL || full[0] == '\0') {
        snprintf(out, cap, "/");
        return;
    }
    if (root != NULL) {
        const size_t n = strlen(root);
        if (n > 0 && strncmp(full, root, n) == 0) {
            const char* rel = full + n;
            snprintf(out, cap, "%s", rel[0] != '\0' ? rel : "/");
            return;
        }
    }
    snprintf(out, cap, "%s", full);
}
