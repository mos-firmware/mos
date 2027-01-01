/* Physical order is MRU first. Holes left by Forget cost no writes.
 * Slot zero remains readable by single-network firmware. */
#include <string.h>
#include "mos_net_creds.h"
#include "mos_secrets.h"

#define APP "core.net"
#define CAP MOS_NET_WIFI_SAVED_MAX
static const char* const names[CAP] = {"wifi.ssid", "wifi.ssid.1", "wifi.ssid.2", "wifi.ssid.3"};
static const char* const keys[CAP] = {"wifi.password", "wifi.password.1", "wifi.password.2", "wifi.password.3"};

typedef struct {
    char name[33];
    char pass[65];
} record_t;

static void wipe(record_t* r) {
    volatile char* p = r->pass;
    for (unsigned i = 0; i < sizeof(r->pass); ++i) p[i] = 0;
}

static bool load(unsigned i, record_t* r) {
    if (!mos_secrets_get(APP, names[i], r->name, sizeof(r->name)) || !r->name[0] ||
        !mos_secrets_get(APP, keys[i], r->pass, sizeof(r->pass)) || strlen(r->pass) < 8) {
        r->name[0] = 0;
        return false;
    }
    for (const unsigned char* p = (const unsigned char*)r->name; *p; ++p) {
        if (*p < 32 || *p == 127) {
            r->name[0] = 0;
            return false;
        }
    }
    return true;
}

void mos_net_creds_list(mos_net_wifi_saved_t* out) {
    *out = (mos_net_wifi_saved_t){0};
    record_t r;
    for (unsigned i = 0; i < CAP; ++i) {
        if (!load(i, &r)) continue;
        unsigned j = 0;
        while (j < out->count && strcmp(out->ssid[j], r.name)) ++j;
        if (j == out->count) strcpy(out->ssid[out->count++], r.name);
    }
    wipe(&r);
}

bool mos_net_creds_get(const char* name, char password[65]) {
    record_t r;
    bool found = false;
    for (unsigned i = 0; i < CAP; ++i) {
        if (load(i, &r) && !strcmp(r.name, name)) {
            strcpy(password, r.pass);
            found = true;
            break;
        }
    }
    wipe(&r);
    return found;
}

/* Invalidate the name first so a torn write cannot associate a password
 * with the wrong AP. Restore the old pair on a rejected write. */
static bool replace(unsigned i, const char* name, const char* pass) {
    record_t old;
    bool present = load(i, &old);
    bool ok = false;
    char existing[33];
    bool named = present || mos_secrets_get(APP, names[i], existing, sizeof(existing));
    if (present && !strcmp(old.name, name)) {
        ok = !strcmp(old.pass, pass) || mos_secrets_set(APP, keys[i], pass);
    } else if (!named || (*name ? mos_secrets_set(APP, names[i], "")
                                : mos_secrets_remove(APP, names[i]))) {
        bool changed = *name ? mos_secrets_set(APP, keys[i], pass)
                             : !present || mos_secrets_remove(APP, keys[i]);
        ok = changed && (!*name || mos_secrets_set(APP, names[i], name));
        if (!ok && present) {
            if (!changed || mos_secrets_set(APP, keys[i], old.pass))
                mos_secrets_set(APP, names[i], old.name);
        } else if (!ok && changed) {
            mos_secrets_remove(APP, keys[i]);
        }
    }
    wipe(&old);
    return ok;
}

bool mos_net_creds_promote(const char* name, const char* password) {
    if (!name || !*name || strlen(name) > 32 || !password ||
        strlen(password) < 8 || strlen(password) > 64) return false;
    /* Walk backwards from the matching slot, first hole or LRU.
     * Each source survives until its copy succeeds. */
    unsigned end = CAP - 1;
    record_t r, tail;
    for (unsigned i = 0; i < CAP; ++i) {
        if (load(i, &r) && !strcmp(r.name, name)) {
            end = i;
            break;
        }
        if (!r.name[0] && i < end) end = i;
    }
    load(end, &tail);
    unsigned i = end;
    while (i) {
        load(i - 1, &r);
        if (!replace(i, r.name, r.pass)) break;
        --i;
    }
    bool ok = !i && replace(0, name, password);
    if (!ok && i < end) {
        for (unsigned j = i + 1; j < end; ++j) {
            load(j + 1, &r);
            replace(j, r.name, r.pass);
        }
        replace(end, tail.name, tail.pass);
    }
    wipe(&tail);
    wipe(&r);
    return ok;
}

bool mos_net_creds_remove(const char* name) {
    record_t r;
    bool found = false, ok = true;
    /* Remove any stale duplicate left by an interrupted promotion first. */
    for (int i = CAP - 1; i >= 0 && ok; --i) {
        if (!load(i, &r) || strcmp(name, r.name)) continue;
        found = true;
        unsigned next = 1;
        if (!i) while (next < CAP && !load(next, &r)) ++next;
        if (!i && next < CAP) {
            ok = replace(0, r.name, r.pass) && replace(next, "", "");
        } else {
            ok = replace(i, "", "");
        }
    }
    wipe(&r);
    return found && ok;
}
