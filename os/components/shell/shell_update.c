/* Automatic Wi-Fi app update checks (runtime mos_update_check_start()).
 *
 * On Wi-Fi, 30 s after boot and then once a day, the shell asks the runtime to
 * copy new and changed packages from the PC's update server into the SD
 * catalog. Nothing installs on its own: a toast says how many updates are
 * ready and Add app installs them with one tap (Update all). Checks wait while
 * an install runs. Add app can also start one (Check for updates). */
#include <stdio.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "mos_firmware.h"
#include "mos_net.h"
#include "mos_runtime.h"
#include "shell_internal.h"

static const char* TAG = "mos.update";

/* services/net is optional at link time (see shell CMakeLists). */
extern int mos_net_wifi_status(mos_net_wifi_status_t* out) __attribute__((weak));

#define UPDATE_POLL_MS 5000
#define UPDATE_FIRST_US (30LL * 1000 * 1000)
#define UPDATE_EVERY_US (24LL * 3600 * 1000 * 1000)
#define UPDATE_RETRY_US (10LL * 60 * 1000 * 1000)

static lv_timer_t* s_timer;
static int64_t s_next_us;
static bool s_watching;
static bool s_announce; /* automatic check: toast the result */
static int64_t s_confirm_us; /* keep a new mOS build once it has run this long */

static bool wifi_connected(void) {
    if (mos_net_wifi_status == NULL) return false;
    mos_net_wifi_status_t st;
    return mos_net_wifi_status(&st) == 0 && st.state == MOS_NET_WIFI_CONNECTED;
}

static bool install_busy(void) {
    mos_app_install_status_t st;
    mos_app_install_status(&st);
    return st.busy;
}

static bool start_check(bool announce) {
    /* The firmware worker owns /firmwares and flash while it runs. */
    if (install_busy() || mos_firmware_busy() || !mos_update_check_start()) return false;
    s_watching = true;
    s_announce = announce;
    ESP_LOGI(TAG, "check start (%s)", announce ? "automatic" : "Add app");
    return true;
}

static void update_timer_cb(lv_timer_t* t) {
    (void)t;
    const int64_t now = esp_timer_get_time();
    if (s_confirm_us && now >= s_confirm_us) {
        s_confirm_us = 0;
        mos_firmware_confirm_boot(); /* rollback trial: this build stayed up */
    }
    if (s_watching) {
        mos_update_status_t st;
        mos_update_status(&st);
        if (st.busy) return;
        s_watching = false;
        lv_timer_set_period(s_timer, UPDATE_POLL_MS);
        ESP_LOGI(TAG, "check done server=%s listed=%d downloaded=%d updates=%d failed=%d: %s",
                 st.server, st.listed, st.downloaded, st.updates, st.failed, st.message);
        if (st.failed && s_announce) s_next_us = now + UPDATE_RETRY_US;
        if (mos_addapp_visible()) {
            mos_addapp_update_done();
        } else if (s_announce && (st.updates > 0 || st.firmware_ready) &&
                   mos_shell_mode() == MOS_UI_HOME) {
            char text[128];
            if (st.firmware_ready && st.updates > 0) {
                snprintf(text, sizeof(text), "%d app update%s and an mOS update are ready.",
                         st.updates, st.updates == 1 ? "" : "s");
            } else if (st.firmware_ready) {
                snprintf(text, sizeof(text),
                         "mOS update ready: Settings > Software update.");
            } else {
                snprintf(text, sizeof(text), "%d app update%s ready. Open Add app to install.",
                         st.updates, st.updates == 1 ? "" : "s");
            }
            mos_ui_toast(text);
        }
        return;
    }
    if (now < s_next_us || !wifi_connected()) return;
    if (start_check(true)) s_next_us = now + UPDATE_EVERY_US;
}

void mos_update_ui_init(void) {
    if (s_timer) return;
    s_next_us = esp_timer_get_time() + UPDATE_FIRST_US;
    s_confirm_us = s_next_us;
    s_timer = lv_timer_create(update_timer_cb, UPDATE_POLL_MS, NULL);
}

bool mos_update_ui_check_now(void) {
    if (s_watching) return true;
    if (!start_check(false)) return false;
    s_next_us = esp_timer_get_time() + UPDATE_EVERY_US;
    if (s_timer) lv_timer_set_period(s_timer, 500);
    return true;
}

bool mos_update_ui_busy(void) { return s_watching; }
