/* Network file sharing: public API, access code and URL, thin wrapper over the
 * HTTP front end in fileshare_http.c.
 *
 * The card is NOT unmounted: FatFS keeps serving the rest of the system while a
 * browser reads and writes through the same VFS. That is the difference from
 * USB disk mode, which owns the card exclusively.
 */
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"

#include "mos_fileshare.h"
#include "mos_hal.h"
#include "mos_net.h"
#include "mos_services.h"
#include "mos_usbdisk.h"

#include "fileshare_http.h"

static const char* TAG = "fileshare";

#define CODE_KEY "transfer.code"

static char s_code[8];
static bool s_running;

/* services/net is linked by the application but may be absent in a stripped
 * image; keep the call weak like the shell's control centre does. */
extern int mos_net_wifi_status(mos_net_wifi_status_t* out) __attribute__((weak));
/* Same for USB disk mode: only its state is read here, to refuse a start while
 * the card is handed to a PC. Declared weak so this component links alone. */
extern mos_usbdisk_state_t mos_usbdisk_state(void) __attribute__((weak));
extern bool mos_firmware_busy(void) __attribute__((weak));

/* --------------------------------------------------------------- access code -- */

static void ensure_code(void) {
    if (s_code[0] != '\0') return;
    int32_t v = mos_svc_settings_get_int(CODE_KEY, 0);
    if (v < 1000 || v > 9999) {
        v = 1000 + (int32_t)(esp_random() % 9000);
        if (!mos_svc_settings_set_int(CODE_KEY, v)) {
            ESP_LOGW(TAG, "could not persist the access code (this boot only)");
        }
    }
    snprintf(s_code, sizeof(s_code), "%04d", (int)v);
}

const char* mos_fileshare_code(void) {
    ensure_code();
    return s_code;
}

/* --------------------------------------------------------------------- URL -- */

void mos_fileshare_url(char* out, size_t cap) {
    if (out == NULL || cap == 0) return;
    out[0] = '\0';
    if (!s_running) return;

    mos_net_wifi_status_t st;
    memset(&st, 0, sizeof(st));
    if (mos_net_wifi_status != NULL && mos_net_wifi_status(&st) == 0 &&
        st.state == MOS_NET_WIFI_CONNECTED && st.ip[0] != '\0') {
        snprintf(out, cap, "http://%s:%d", st.ip, MOS_FILESHARE_PORT);
    }
}

/* ----------------------------------------------------------------- service -- */

/* USB disk mode owns the card; refuse to serve it concurrently. */
static bool usb_owns_card(void) {
    if (mos_usbdisk_state == NULL) return false;
    const mos_usbdisk_state_t st = mos_usbdisk_state();
    return st == MOS_USBDISK_STATE_ENABLING || st == MOS_USBDISK_STATE_ACTIVE ||
           st == MOS_USBDISK_STATE_DISABLING || st == MOS_USBDISK_STATE_WAITING;
}

int mos_fileshare_start(void) {
    if (mos_firmware_busy && mos_firmware_busy()) return MOS_FILESHARE_ERR_BUSY;
    if (s_running) return MOS_FILESHARE_OK;
    if (!mos_hal_sd_ready()) {
        ESP_LOGW(TAG, "start refused: no SD card");
        return MOS_FILESHARE_ERR_NO_CARD;
    }
    if (usb_owns_card()) {
        ESP_LOGW(TAG, "start refused: USB disk mode owns the card");
        return MOS_FILESHARE_ERR_BUSY;
    }
    ensure_code();
    const int rc = fileshare_http_start(mos_hal_sd_root(), s_code);
    if (rc != MOS_FILESHARE_OK) return rc;
    s_running = true;
    char url[48];
    mos_fileshare_url(url, sizeof(url));
    ESP_LOGI(TAG, "network transfer on port %d (code %s%s%s)", MOS_FILESHARE_PORT, s_code,
             url[0] ? ", " : "", url);
    return MOS_FILESHARE_OK;
}

int mos_fileshare_stop(void) {
    if (!s_running) {
        (void)fileshare_http_stop();
        return MOS_FILESHARE_OK;
    }
    (void)fileshare_http_stop();
    s_running = false;
    ESP_LOGI(TAG, "network transfer stopped");
    return MOS_FILESHARE_OK;
}

bool mos_fileshare_running(void) { return s_running; }

uint32_t mos_fileshare_requests(void) { return fileshare_http_requests(); }
