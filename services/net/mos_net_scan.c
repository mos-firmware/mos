/* Pure scan-list shaping: hidden SSIDs, duplicate SSIDs and ordering.
 *
 * Kept out of mos_net_wifi.c so host_test/ can cover it without ESP-IDF: the
 * radio call is thin, the list rules are where mistakes hide (an SSID can be
 * 32 bytes without a terminator in the driver's record, and a mesh or a
 * repeater reports the same name from several BSSIDs).
 */
#include <string.h>

#include "mos_net.h"
#include "mos_net_internal.h"

#define SSID_CAP 32

int mos_net_scan_merge(const mos_net_scan_hit_t* hits, size_t count,
                       mos_net_wifi_ap_t* out, size_t max) {
    if (out == NULL || max == 0) {
        return 0;
    }
    int n = 0;
    for (size_t i = 0; hits != NULL && i < count; ++i) {
        const char* ssid = hits[i].ssid != NULL ? hits[i].ssid : "";
        /* The driver's record is 33 bytes; a 32-byte SSID need not be
         * terminated, so a full field is a valid name, not a bad one. */
        size_t len = strnlen(ssid, SSID_CAP);
        if (len == 0) {
            continue; /* hidden network */
        }

        /* Same name already listed? Keep the stronger radio's numbers. */
        int duplicate = -1;
        for (int j = 0; j < n; ++j) {
            if (strncmp(out[j].ssid, ssid, len) == 0 && out[j].ssid[len] == '\0') {
                duplicate = j;
                break;
            }
        }
        if (duplicate >= 0) {
            if (hits[i].rssi > out[duplicate].rssi) {
                mos_net_wifi_ap_t ap = out[duplicate];
                ap.rssi = (int8_t)hits[i].rssi;
                ap.channel = (uint8_t)hits[i].channel;
                ap.auth = (mos_net_wifi_auth_t)hits[i].auth;
                /* Keep the list sorted: a repeater can be stronger than the
                 * first copy that was seen. */
                int pos = duplicate;
                while (pos > 0 && out[pos - 1].rssi < ap.rssi) {
                    out[pos] = out[pos - 1];
                    --pos;
                }
                out[pos] = ap;
            }
            continue;
        }

        /* Insert in signal order (strongest first), keeping the best `max`. */
        int pos = n;
        while (pos > 0 && out[pos - 1].rssi < hits[i].rssi) {
            --pos;
        }
        if (n < (int)max) {
            ++n;
            memmove(&out[pos + 1], &out[pos], sizeof(out[0]) * (size_t)(n - 1 - pos));
        } else if (pos < n) {
            memmove(&out[pos + 1], &out[pos], sizeof(out[0]) * (size_t)(n - 1 - pos));
        } else {
            continue; /* list is full and this AP is the weakest so far */
        }
        mos_net_wifi_ap_t* ap = &out[pos];
        memset(ap, 0, sizeof(*ap));
        memcpy(ap->ssid, ssid, len);
        ap->ssid[len] = '\0';
        ap->rssi = (int8_t)hits[i].rssi;
        ap->channel = (uint8_t)hits[i].channel;
        ap->auth = (mos_net_wifi_auth_t)hits[i].auth;
    }
    return n;
}
