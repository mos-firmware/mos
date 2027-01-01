/* Mos shell: resident firmware roles and dock pins. See shell_firmware_items.h. */
#include <stdio.h>
#include <string.h>

#include "mos_services.h"
#include "shell_firmware_items.h"

#define PIN_ID_MAX 48
#define PIN_LIST_MAX 8

bool mos_fwi_dual(void) { return mos_firmware_roles() >= 2; }

int mos_fwi_role_count(void) { return mos_fwi_dual() ? 2 : 1; }

void mos_fwi_status(int role, mos_firmware_status_t* st) {
    if (role == 1 && mos_fwi_dual()) {
        mos_firmware_role_status(MOS_FIRMWARE_ROLE_WRITER, st);
    } else {
        mos_firmware_role_status(MOS_FIRMWARE_ROLE_READER, st);
    }
}

const char* mos_fwi_role_name(int role) { return role == 1 ? "Writer" : "Reader"; }

const char* mos_fwi_kind(int role, const char* firmware_id) {
    if (mos_fwi_dual()) return mos_fwi_role_name(role);
    /* Same ids as the firmware component's role allow-list. */
    static const char* const readers[] = {"crosspoint", "crossink"};
    static const char* const writers[] = {"microslate", "xtype", "draftling"};
    if (firmware_id) {
        for (size_t i = 0; i < sizeof(writers) / sizeof(writers[0]); ++i)
            if (!strcmp(firmware_id, writers[i])) return "Writer";
        for (size_t i = 0; i < sizeof(readers) / sizeof(readers[0]); ++i)
            if (!strcmp(firmware_id, readers[i])) return "Reader";
    }
    return "Firmware";
}

void mos_fwi_card_id(const mos_firmware_status_t* st, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!st || !st->id[0]) return;
    snprintf(out, cap, MOS_FW_CARD_PREFIX "%s", st->id);
}

bool mos_fwi_card_ready(const mos_firmware_status_t* st) {
    return st && st->enabled && st->installed && !st->pending;
}

/* ---------------------------------------------------------------- dock ---- */

static int find_id(const char* const* ids, int count, const char* id) {
    for (int i = 0; i < count; ++i)
        if (ids[i] && !strcmp(ids[i], id)) return i;
    return -1;
}

static bool taken(const int* out, int n, int index) {
    for (int i = 0; i < n; ++i)
        if (out[i] == index) return true;
    return false;
}

/* Splits the saved list; returns the number of tokens. */
static int saved_pins(char tokens[PIN_LIST_MAX][PIN_ID_MAX]) {
    char buf[PIN_LIST_MAX * PIN_ID_MAX + PIN_LIST_MAX];
    buf[0] = '\0';
    if (!mos_svc_settings_get(MOS_DOCK_KEY, buf, sizeof(buf))) return 0;
    int n = 0;
    const char* p = buf;
    while (*p && n < PIN_LIST_MAX) {
        const char* end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > 0 && len < PIN_ID_MAX) {
            memcpy(tokens[n], p, len);
            tokens[n][len] = '\0';
            ++n;
        }
        if (!end) break;
        p = end + 1;
    }
    return n;
}

int mos_dock_select(const char* const* ids, int count, int out[MOS_DOCK_MAX]) {
    int n = 0;
    char tokens[PIN_LIST_MAX][PIN_ID_MAX];
    const int saved = saved_pins(tokens);
    for (int t = 0; t < saved && n < MOS_DOCK_MAX; ++t) {
        const int index = find_id(ids, count, tokens[t]);
        if (index >= 0 && !taken(out, n, index)) out[n++] = index;
    }
    if (n > 0) return n;
    for (int i = 0; i < count && n < MOS_DOCK_MAX; ++i) out[n++] = i;
    return n;
}

bool mos_dock_is_pinned(const char* const* ids, int count, const char* id) {
    if (!id || !id[0]) return false;
    int out[MOS_DOCK_MAX];
    const int n = mos_dock_select(ids, count, out);
    for (int i = 0; i < n; ++i)
        if (ids[out[i]] && !strcmp(ids[out[i]], id)) return true;
    return false;
}

bool mos_dock_set_pinned(const char* const* ids, int count, const char* id, bool pinned) {
    if (!id || !id[0] || strlen(id) >= PIN_ID_MAX) return false;
    int out[MOS_DOCK_MAX];
    int n = mos_dock_select(ids, count, out);
    const char* list[MOS_DOCK_MAX + 1];
    int m = 0;
    bool present = false;
    for (int i = 0; i < n; ++i) {
        if (ids[out[i]] && !strcmp(ids[out[i]], id)) {
            present = true;
            if (!pinned) continue;
        }
        list[m++] = ids[out[i]];
    }
    if (pinned) {
        if (present) return true;
        if (find_id(ids, count, id) < 0 || m >= MOS_DOCK_MAX) return false;
        list[m++] = ids[find_id(ids, count, id)];
    } else if (!present) {
        return true;
    }
    char joined[MOS_DOCK_MAX * PIN_ID_MAX + MOS_DOCK_MAX];
    joined[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < m; ++i) {
        const int w = snprintf(joined + used, sizeof(joined) - used, "%s%s", i ? "," : "", list[i]);
        if (w < 0 || (size_t)w >= sizeof(joined) - used) return false;
        used += (size_t)w;
    }
    return mos_svc_settings_set(MOS_DOCK_KEY, joined);
}
