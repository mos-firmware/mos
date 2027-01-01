#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "mos_net_creds.h"
#include "mos_net_candidates.h"
#include "mos_secrets.h"

static const char* const keys[] = {
    "wifi.ssid", "wifi.password", "wifi.ssid.1", "wifi.password.1",
    "wifi.ssid.2", "wifi.password.2", "wifi.ssid.3", "wifi.password.3"
};
static char values[8][80];
static int writes, reject;

static char* lookup(const char* app, const char* key) {
    assert(!strcmp(app, "core.net"));
    for (int i = 0; i < 8; ++i)
        if (!strcmp(keys[i], key)) return values[i];
    assert(0);
    return NULL;
}

bool mos_secrets_get(const char* app, const char* key, char* out, uint32_t size) {
    const char* v = lookup(app, key);
    if (!*v || strlen(v) >= size) return false;
    strcpy(out, v);
    return true;
}

bool mos_secrets_set(const char* app, const char* key, const char* value) {
    if (++writes == reject) return false;
    strcpy(lookup(app, key), value);
    return true;
}

bool mos_secrets_remove(const char* app, const char* key) {
    return mos_secrets_set(app, key, "");
}

static void order(const char* expected) {
    mos_net_wifi_saved_t list;
    mos_net_creds_list(&list);
    assert(list.count == strlen(expected));
    for (unsigned i = 0; i < list.count; ++i) {
        char pass[65];
        assert(list.ssid[i][0] == expected[i]);
        assert(mos_net_creds_get(list.ssid[i], pass) && pass[0] == expected[i]);
    }
    if (*expected) assert(values[0][0] == *expected && values[1][0] == *expected);
}

int main(void) {
    order("");
    strcpy(values[0], "A");
    order("");
    memset(values[1], 'a', 65);
    order("");
    strcpy(values[1], "A-initial");
    order("A");
    assert(mos_net_creds_promote("A", "A-initial") && !writes);
    assert(mos_net_creds_promote("B", "B-initial"));
    assert(mos_net_creds_promote("C", "C-initial"));
    assert(mos_net_creds_promote("D", "D-initial"));
    order("DCBA");
    for (reject = 1; reject <= 12; ++reject) {
        writes = 0;
        assert(!mos_net_creds_promote("E", "E-initial"));
        order("DCBA");
    }
    reject = 0;
    assert(mos_net_creds_promote("B", "B-changed"));
    order("BDCA");
    assert(!strcmp(values[1], "B-changed"));
    assert(mos_net_creds_promote("E", "E-initial"));
    order("EBDC");
    mos_net_wifi_saved_t q;
    mos_net_creds_list(&q);
    candidates_advance(&q, true);
    assert(q.count == 3 && !strcmp(q.ssid[0], "B"));
    candidates_advance(&q, false);
    assert(!strcmp(q.ssid[0], "D") && !strcmp(q.ssid[2], "B"));
    candidates_remove(&q, "C");
    candidates_advance(&q, true);
    candidates_advance(&q, true);
    assert(!q.count);
    order("EBDC");
    assert(mos_net_creds_remove("B"));
    order("EDC");
    assert(mos_net_creds_promote("C", "C-changed"));
    order("CED");
    assert(mos_net_creds_remove("C"));
    order("ED");
    assert(mos_net_creds_promote("F", "F-initial"));
    order("FED");
    assert(mos_net_creds_remove("E") && mos_net_creds_remove("F") && mos_net_creds_remove("D"));
    order("");
    assert(!mos_net_creds_promote("bad", "short"));
    memset(values[0], 'X', 33);
    strcpy(values[1], "A-initial");
    order("");
    puts("saved Wi-Fi credentials and candidates passed");
}
