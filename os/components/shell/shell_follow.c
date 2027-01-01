#include "shell_follow.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void shell_follow_reset(shell_follow_state_t* st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->active_audio_index = -1;
    st->text_chapter = -1;
    for (int i = 0; i < SHELL_FOLLOW_MAX_CHAPTERS; ++i) {
        st->chapters[i].chapter = -1;
        st->chapters[i].spine = -1;
    }
}

void shell_follow_normalize(const char* in, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!in) return;
    char buf[SHELL_FOLLOW_PATH_MAX];
    if (in[0] == '/') snprintf(buf, sizeof(buf), "%s", in);
    else if (strncmp(in, "user/", 5) == 0 || strcmp(in, "user") == 0)
        snprintf(buf, sizeof(buf), "/sdcard/metalio/e-ink/%s", in);
    else if (strncmp(in, "sd/", 3) == 0)
        snprintf(buf, sizeof(buf), "/sdcard/metalio/e-ink/%s", in + 3);
    else snprintf(buf, sizeof(buf), "%s", in);
    size_t j = 0;
    for (size_t i = 0; buf[i] && j + 1 < cap; ++i) {
        if (buf[i] == '/' && i > 0 && buf[i - 1] == '/') continue;
        out[j++] = buf[i];
    }
    out[j] = '\0';
    if (j > 0 && out[j - 1] == '/') out[j - 1] = '\0';
}

bool shell_follow_folder(const char* path, char out[SHELL_FOLLOW_PATH_MAX]) {
    shell_follow_normalize(path, out, SHELL_FOLLOW_PATH_MAX);
    const char* marker = "/audiobooks/";
    char* root = strstr(out, marker);
    if (!root) return false;
    char* book = root + strlen(marker);
    char* slash = strchr(book, '/');
    if (!slash || slash == book || !slash[1]) return false;
    *slash = '\0';
    return true;
}

static bool json_get_string(const char* json, const char* key, char* out, size_t cap) {
    if (!json || !key || !out || cap == 0) return false;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ':') ++p;
    if (*p != '"') return false;
    ++p;
    size_t j = 0;
    while (*p && *p != '"' && j + 1 < cap) {
        if (*p == '\\') {
            ++p;
            if (*p == 'n') out[j++] = '\n';
            else if (*p == 't') out[j++] = '\t';
            else if (*p) out[j++] = *p;
        } else {
            out[j++] = *p;
        }
        ++p;
    }
    out[j] = '\0';
    if (j == 0) return false; /* empty value is not a usable string */
    return true;
}

static bool json_get_int(const char* json, const char* key, int* out, bool* present) {
    if (present) *present = false;
    if (!json || !key || !out) return false;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ':') ++p;
    if (strncmp(p, "null", 4) == 0) return false;
    if (*p != '-' && (*p < '0' || *p > '9')) return false;
    int v = 0, neg = 0;
    if (*p == '-') { neg = 1; ++p; }
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); ++p; }
    *out = neg ? -v : v;
    if (present) *present = true;
    return true;
}

void shell_follow_parse(const char* json, size_t len, shell_follow_state_t* st) {
    shell_follow_reset(st);
    if (!st) return;
    if (!json || len == 0) {
        snprintf(st->status, sizeof(st->status), "Audio only (no book.json)");
        return;
    }
    /* ensure NUL termination */
    char* buf = malloc(len + 1);
    if (!buf) { snprintf(st->status, sizeof(st->status), "Out of memory"); return; }
    memcpy(buf, json, len);
    buf[len] = '\0';

    /* version */
    int version = 1;
    bool vp = false;
    json_get_int(buf, "version", &version, &vp);
    if (vp && version != 1) {
        snprintf(st->status, sizeof(st->status), "Unsupported book.json version");
        free(buf);
        return;
    }

    /* epub */
    char epub[SHELL_FOLLOW_PATH_MAX];
    epub[0] = '\0';
    if (json_get_string(buf, "epub", epub, sizeof(epub))) {
        snprintf(st->epub, sizeof(st->epub), "%s", epub);
        st->has_epub = true;
    }

    /* chapters */
    const char* cp = strstr(buf, "\"chapters\"");
    if (!cp) {
        snprintf(st->status, sizeof(st->status), "Audio only (no chapters)");
        free(buf);
        st->parse_ok = true;
        return;
    }
    const char* arr = strchr(cp, '[');
    if (!arr) {
        snprintf(st->status, sizeof(st->status), "Audio only (no chapters)");
        free(buf);
        st->parse_ok = true;
        return;
    }
    const char* p = arr;
    while (*p && st->chapter_count < SHELL_FOLLOW_MAX_CHAPTERS) {
        if (*p == '{') {
            const char* start = p;
            int d = 0;
            const char* q = p;
            while (*q) {
                if (*q == '{') ++d;
                else if (*q == '}') { --d; if (d == 0) break; }
                ++q;
            }
            if (*q != '}') break;
            size_t olen = (size_t)(q - start + 1);
            char obj[4096];
            if (olen >= sizeof(obj)) olen = sizeof(obj) - 1;
            memcpy(obj, start, olen);
            obj[olen] = '\0';

            shell_follow_chapter_t* ch = &st->chapters[st->chapter_count];
            memset(ch, 0, sizeof(*ch));
            ch->chapter = -1;
            ch->spine = -1;

            char audio[SHELL_FOLLOW_PATH_MAX];
            audio[0] = '\0';
            if (json_get_string(obj, "audio", audio, sizeof(audio))) {
                snprintf(ch->audio, sizeof(ch->audio), "%s", audio);
            }
            int v; bool pr;
            if (json_get_int(obj, "chapter", &v, &pr) && pr) { ch->chapter = v; ch->has_chapter = true; }
            if (json_get_int(obj, "offset", &v, &pr) && pr) { ch->offset = v; ch->has_offset = true; }
            if (json_get_int(obj, "spine", &v, &pr) && pr) { ch->spine = v; ch->has_spine = true; }

            if (ch->audio[0]) st->chapter_count++;
            p = q + 1;
        } else {
            ++p;
        }
    }
    free(buf);

    /* validate mapping */
    st->mapping_valid = true;
    int prev_ch = -1, prev_off = 0;
    bool have_prev_txt = false;
    int prev_spine = -1;
    bool have_prev_spine = false;
    for (int i = 0; i < st->chapter_count; ++i) {
        shell_follow_chapter_t* ch = &st->chapters[i];
        /* range checks */
        if (ch->has_chapter) {
            if (ch->chapter < 0 || ch->chapter > 1000000) {
                ch->has_chapter = false;
                ch->chapter = -1;
                st->mapping_valid = false;
            }
            if (ch->has_offset && ch->offset < 0) {
                ch->has_offset = false;
                ch->offset = 0;
                st->mapping_valid = false;
            }
        }
        if (ch->has_spine) {
            if (ch->spine < 0 || ch->spine > 1000000) {
                ch->has_spine = false;
                ch->spine = -1;
                st->mapping_valid = false;
            }
        }
        /* nondecreasing txt */
        if (ch->has_chapter) {
            int mc = ch->chapter;
            int mo = ch->has_offset ? ch->offset : 0;
            if (have_prev_txt && (mc < prev_ch || (mc == prev_ch && mo < prev_off))) {
                st->mapping_valid = false;
            }
            prev_ch = mc;
            prev_off = mo;
            have_prev_txt = true;
        }
        /* nondecreasing spine */
        if (ch->has_spine) {
            if (have_prev_spine && ch->spine < prev_spine) {
                st->mapping_valid = false;
            }
            prev_spine = ch->spine;
            have_prev_spine = true;
        }
    }
    if (st->chapter_count == 0) {
        st->mapping_valid = false;
        snprintf(st->status, sizeof(st->status), "Audio only (no chapters)");
    } else if (!st->mapping_valid) {
        snprintf(st->status, sizeof(st->status), "Read-along unavailable (bad mapping)");
    } else {
        snprintf(st->status, sizeof(st->status), "Audio only");
    }
    st->parse_ok = true;
}

void shell_follow_associate(shell_follow_state_t* st, const char* open_book_path) {
    if (!st) return;
    st->associated = false;
    st->mapping_enabled = false;
    st->epub_pending = false;
    if (!st->parse_ok || !st->has_epub) {
        if (st->status[0] == '\0') snprintf(st->status, sizeof(st->status), "Audio only (no epub)");
        return;
    }
    /* resolve epub path */
    char epubabs[SHELL_FOLLOW_PATH_MAX];
    /* If epub already absolute or user/, normalize directly; do not double-prefix. */
    if (st->epub[0] == '/' ) {
        shell_follow_normalize(st->epub, epubabs, sizeof(epubabs));
    } else if (strncmp(st->epub, "user/", 5) == 0) {
        shell_follow_normalize(st->epub, epubabs, sizeof(epubabs));
    } else {
        char tmp[SHELL_FOLLOW_PATH_MAX * 2];
        snprintf(tmp, sizeof(tmp), "user/%s", st->epub);
        shell_follow_normalize(tmp, epubabs, sizeof(epubabs));
    }
    char opennorm[SHELL_FOLLOW_PATH_MAX];
    shell_follow_normalize(open_book_path ? open_book_path : "", opennorm, sizeof(opennorm));

    if (strcmp(epubabs, opennorm) != 0) {
        snprintf(st->status, sizeof(st->status), "Not the open book");
        return;
    }
    st->associated = true;

    /* determine text kind from epub extension */
    const char* ext = strrchr(st->epub, '.');
    bool is_txt = (ext && strcasecmp(ext, ".txt") == 0);
    bool is_epub = (ext && strcasecmp(ext, ".epub") == 0);

    if (!st->mapping_valid) {
        snprintf(st->status, sizeof(st->status), "Read-along unavailable (bad mapping)");
        return;
    }
    if (is_txt) {
        bool any = false;
        for (int i = 0; i < st->chapter_count; ++i)
            if (st->chapters[i].has_chapter) { any = true; break; }
        if (!any) {
            snprintf(st->status, sizeof(st->status), "Read-along unavailable for this book");
            return;
        }
        st->mapping_enabled = true;
        snprintf(st->status, sizeof(st->status), "Read-along ready");
    } else if (is_epub) {
        st->epub_pending = true;
        st->mapping_enabled = false;
        snprintf(st->status, sizeof(st->status), "Read-along unavailable for this book");
    } else {
        snprintf(st->status, sizeof(st->status), "Read-along unavailable for this book");
    }
}

int shell_follow_find_audio(const shell_follow_state_t* st,
                           const char* session_path,
                           const char* book_folder_path) {
    if (!st || !session_path || !book_folder_path) return -1;
    /* compute relative path of session_path within book_folder_path */
    char norm_session[SHELL_FOLLOW_PATH_MAX];
    char norm_folder[SHELL_FOLLOW_PATH_MAX];
    shell_follow_normalize(session_path, norm_session, sizeof(norm_session));
    shell_follow_normalize(book_folder_path, norm_folder, sizeof(norm_folder));

    const char* rel = norm_session;
    /* strip folder prefix */
    size_t flen = strlen(norm_folder);
    if (strncmp(norm_session, norm_folder, flen) == 0 && norm_session[flen] == '/') {
        rel = norm_session + flen;
        if (*rel == '/') ++rel;
    } else {
        /* fall back to basename? No—require full relative path match. */
        return -1;
    }
    for (int i = 0; i < st->chapter_count; ++i) {
        if (strcasecmp(st->chapters[i].audio, rel) == 0) return i;
    }
    return -1;
}

int shell_follow_text_chapter(const shell_follow_state_t* st, int audio_index) {
    if (!st || audio_index < 0 || audio_index >= st->chapter_count) return -1;
    if (!st->mapping_enabled) return -1;
    if (!st->chapters[audio_index].has_chapter) return -1;
    return st->chapters[audio_index].chapter;
}

void shell_follow_update(shell_follow_state_t* st, int audio_index) {
    if (!st) return;
    st->active_audio_index = audio_index;
    st->text_chapter = shell_follow_text_chapter(st, audio_index);
}