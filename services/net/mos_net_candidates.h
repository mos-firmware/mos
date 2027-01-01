#pragma once
#include <string.h>
#include "mos_net.h"

/* Current candidate is always first. Rotate absent APs and retire rejected
 * ones until a new explicit join. Never retain passwords in the queue. */
static inline void candidates_remove(mos_net_wifi_saved_t* q, const char* name) {
    for (unsigned i = 0; i < q->count; ++i) {
        if (strcmp(q->ssid[i], name)) continue;
        --q->count;
        memmove(&q->ssid[i], &q->ssid[i + 1], (q->count - i) * sizeof(q->ssid[0]));
        return;
    }
}

static inline void candidates_advance(mos_net_wifi_saved_t* q, bool rejected) {
    if (!q->count) return;
    char name[33];
    strcpy(name, q->ssid[0]);
    candidates_remove(q, name);
    if (!rejected) strcpy(q->ssid[q->count++], name);
}
