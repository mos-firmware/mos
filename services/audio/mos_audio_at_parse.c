#include "mos_audio_at_parse.h"

#include <stdio.h>
#include <string.h>

static bool is_space(char c) {
    return c == ' ' || c == '\t';
}

static bool is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static void copy_trimmed(char* dst, size_t cap, const char* src, size_t len) {
    while (len > 0 && is_space(src[len - 1])) {
        --len;
    }
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static bool starts_with(const char* s, const char* prefix) {
    const size_t n = strlen(prefix);
    return strncmp(s, prefix, n) == 0;
}

/* Version replies are "AT+GVER=Vmajor.minor..." with a restricted charset
 * (vendor: letters, digits, . - _ +). Anything else is ignored, not an error. */
static bool parse_version(const char* line, char* out, size_t cap) {
    static const char prefix[] = "AT+GVER=";
    if (!starts_with(line, prefix)) {
        return false;
    }
    const char* v = line + sizeof(prefix) - 1;
    const size_t len = strlen(v);
    if (len < 2 || len >= cap || v[0] != 'V') {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const char c = v[i];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '.' || c == '-' || c == '_' || c == '+';
        if (!ok) {
            return false;
        }
    }
    memcpy(out, v, len + 1);
    return true;
}

static bool parse_mode(const char* line, int* mode) {
    static const char prefix[] = "SET MODE ";
    if (!starts_with(line, prefix)) {
        return false;
    }
    const char* p = line + sizeof(prefix) - 1;
    if (*p < '0' || *p > '9') {
        return false;
    }
    int value = *p - '0';
    ++p;
    if (*p >= '0' && *p <= '9') { /* two-digit modes do not exist yet, but be safe */
        value = value * 10 + (*p - '0');
        ++p;
    }
    if (*p != '\0' && !is_space(*p)) {
        return false;
    }
    *mode = value;
    return true;
}

bool mos_at_address_valid(const char* address) {
    if (address == NULL) {
        return false;
    }
    for (int i = 0; i < MOS_AT_ADDR_LEN; ++i) {
        if (!is_hex(address[i])) { /* also stops at an early NUL */
            return false;
        }
    }
    return address[MOS_AT_ADDR_LEN] == '\0';
}

void mos_at_scan_begin(mos_at_state_t* st) {
    st->found_count = 0;
    st->inquiring = true;
    st->scan_failed = false;
    st->connect = MOS_AT_CONNECT_IDLE;
    ++st->bt_gen;
    ++st->revision;
}

void mos_at_scan_abort(mos_at_state_t* st) {
    if (st->inquiring) {
        st->inquiring = false;
        st->scan_failed = true;
        ++st->bt_gen;
        ++st->revision;
    }
}

void mos_at_connect_begin(mos_at_state_t* st, const char* address) {
    st->connect = MOS_AT_CONNECT_PENDING;
    snprintf(st->target, sizeof(st->target), "%s", address);
    for (size_t i = 0; i < st->found_count; ++i) {
        if (strcmp(st->found[i].address, address) == 0 && st->found[i].name[0] != '\0') {
            snprintf(st->target, sizeof(st->target), "%s", st->found[i].name);
            break;
        }
    }
    ++st->bt_gen;
    ++st->revision;
}

void mos_at_connect_abort(mos_at_state_t* st) {
    if (st->connect == MOS_AT_CONNECT_PENDING) {
        st->connect = MOS_AT_CONNECT_FAILED;
        ++st->bt_gen;
        ++st->revision;
    }
}

/* Repeated discovery lines for one address update the name in place. */
static void add_found(mos_at_state_t* st, const char* payload) {
    char address[MOS_AT_ADDR_LEN + 1];
    memcpy(address, payload, MOS_AT_ADDR_LEN);
    address[MOS_AT_ADDR_LEN] = '\0';
    const char* name = payload + MOS_AT_ADDR_LEN;
    while (is_space(*name)) {
        ++name;
    }
    size_t i = 0;
    while (i < st->found_count && strcmp(st->found[i].address, address) != 0) {
        ++i;
    }
    if (i == st->found_count) {
        if (st->found == NULL || st->found_count >= st->found_cap) {
            return;
        }
        memcpy(st->found[i].address, address, sizeof(address));
        st->found[i].name[0] = '\0';
        ++st->found_count;
    }
    if (*name != '\0') {
        copy_trimmed(st->found[i].name, sizeof(st->found[i].name), name, strlen(name));
    }
    ++st->bt_gen;
}

static void handle_line(mos_at_state_t* st, char* line) {
    /* Leading spaces are noise; the vendor skips them before matching. */
    while (is_space(*line)) {
        ++line;
    }
    if (*line == '\0') {
        return;
    }

    if (st->on_line != NULL) {
        st->on_line(st->on_line_ctx, line);
    }

    /* Every complete line is recorded, including replies we do not model, so
     * the AT+SAMPLE probe can report exactly what the chip said. */
    if (line[0] != '\0') {
        snprintf(st->last_line, sizeof(st->last_line), "%s", line);
        ++st->line_gen;
    }

    /* Binary/key-value storage replies are not ours; they belong to the
     * factory tools and must not disturb the status text. */
    if (starts_with(line, "AT+WDATA=") || starts_with(line, "AT+RDATA=") || starts_with(line, "AT+FLUSHDATA=")) {
        ++st->revision;
        return;
    }

    int mode = 0;
    if (parse_mode(line, &mode)) {
        if (mode != st->mode) {
            st->connected = false; /* the link belonged to the previous mode */
        }
        st->mode = mode;
        ++st->ack_gen;
        /* A mode change ends whatever the radio was doing. */
        mos_at_scan_abort(st);
        mos_at_connect_abort(st);
        ++st->revision;
        return;
    }

    char version[MOS_AT_VERSION_MAX];
    if (parse_version(line, version, sizeof(version))) {
        if (strcmp(version, st->version) != 0) {
            strcpy(st->version, version);
            ++st->version_gen;
            ++st->revision;
        }
        return;
    }

    static const char name_prefix[] = "AT+LOCAL_NAME=";
    if (starts_with(line, name_prefix)) {
        const char* name = line + sizeof(name_prefix) - 1;
        /* A rename reply can echo the whole command; only the post-restart
         * query is a name. */
        if (*name != '\0' && strlen(name) < MOS_AT_TEXT_MAX && !starts_with(name, "AT+SLBN=")) {
            if (strcmp(name, st->name) != 0) {
                strcpy(st->name, name);
                ++st->name_gen;
                ++st->revision;
            }
        }
        return;
    }

    if (strcmp(line, "ERROR") == 0 || starts_with(line, "ERROR ") || strcmp(line, "FAIL") == 0 ||
        starts_with(line, "FAIL ")) {
        st->error = true;
        ++st->error_gen;
        /* The reply does not name its command. A connect or scan in progress is
         * the likely one; a late CONNECT SUCCESS still corrects it. */
        mos_at_scan_abort(st);
        mos_at_connect_abort(st);
        ++st->revision;
        return;
    }

    if (starts_with(line, "RECONNECT")) {
        const char* name = line + strlen("RECONNECT");
        while (is_space(*name)) {
            ++name;
        }
        st->connected = name[0] != '\0';
        if (name[0] != '\0') {
            copy_trimmed(st->device, sizeof(st->device), name, strlen(name));
        }
        ++st->bt_gen;
        ++st->revision;
        return;
    }

    if (starts_with(line, "AT+BT:")) {
        /* "AT+BT:" + 12 hex address digits + name (no separator). */
        const char* payload = line + strlen("AT+BT:");
        bool ok = true;
        for (int i = 0; i < 12; ++i) {
            if (!is_hex(payload[i])) {
                ok = false;
                break;
            }
        }
        if (ok) {
            add_found(st, payload);
            ++st->revision;
        }
        return;
    }

    if (starts_with(line, "INQUIRING START")) {
        st->inquiring = true;
        st->scan_failed = false;
        ++st->bt_gen;
        ++st->revision;
        return;
    }
    if (starts_with(line, "INQ COMPLETE")) {
        st->inquiring = false;
        ++st->bt_gen;
        ++st->revision;
        return;
    }
    if (starts_with(line, "CONNECT SUCCESS")) {
        st->connected = true;
        st->connect = MOS_AT_CONNECT_OK;
        if (st->target[0] != '\0') {
            snprintf(st->device, sizeof(st->device), "%s", st->target);
            st->target[0] = '\0';
        }
        ++st->bt_gen;
        ++st->revision;
        return;
    }
    if (starts_with(line, "CONNECT TIMEOUT") || starts_with(line, "CONNECT FAILED")) {
        st->connected = false;
        st->connect = MOS_AT_CONNECT_FAILED;
        ++st->bt_gen;
        ++st->revision;
        return;
    }
    if (starts_with(line, "DISC SCO")) {
        st->sco = false;
        ++st->revision;
        return;
    }
    if (starts_with(line, "SETUP SCO")) {
        st->sco = true;
        ++st->revision;
        return;
    }

    /* Unknown but well-formed replies (OK, AT+SHORTCUT=..., MPAUSE, ...) are
     * kept in the raw hook only; they still count as activity. */
    ++st->revision;
}

void mos_at_parse_init(mos_at_state_t* st) {
    memset(st, 0, sizeof(*st));
}

void mos_at_parse_feed(mos_at_state_t* st, const uint8_t* data, size_t len) {
    if (st == NULL || data == NULL) {
        return;
    }
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = data[i];
        /* Both CR and LF terminate a line: the chip mixes them (HID uses CR,
         * ordinary replies CRLF), and a CRLF pair yields an empty line that is
         * ignored above. Read chunks are not message boundaries. */
        if (c == '\r' || c == '\n') {
            if (!st->overflow && st->len > 0) {
                st->line[st->len] = '\0';
                handle_line(st, st->line);
            }
            st->len = 0;
            st->overflow = false;
            continue;
        }
        if (c < 32 || c >= 127) {
            continue; /* control bytes and UTF-8 tails are not part of a reply we parse */
        }
        if (st->len + 1 < sizeof(st->line)) {
            st->line[st->len++] = (char)c;
        } else {
            st->overflow = true; /* drop the oversized line, resync on the next CR */
        }
    }
}

void mos_at_clear_error(mos_at_state_t* st) {
    st->error = false;
}

bool mos_at_error(const mos_at_state_t* st, unsigned* gen) {
    if (gen != NULL) {
        *gen = st->error_gen;
    }
    return st->error;
}
