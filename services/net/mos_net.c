/* Service entry points and human readable error names. */
#include "esp_log.h"

#include "mos_net.h"
#include "mos_net_internal.h"

static const char* TAG = "mos.net";

static bool s_ready;

int mos_net_init(void) {
    if (s_ready) {
        return MOS_NET_OK;
    }
    int rc = mos_net_wifi_init();
    if (rc != MOS_NET_OK) {
        return rc;
    }
    rc = mos_net_cell_init();
    if (rc != MOS_NET_OK) {
        ESP_LOGW(TAG, "interface policy init failed: %d", rc);
    }
    /* esp_http_client logs every request header at DEBUG ("Write header[i]:
     * ..."), which would print CF-Access-Client-Secret to the console. Keep the
     * tag at INFO: SECURITY.md forbids a token in any log. A debug build
     * that raises it again must use a throwaway token. */
    esp_log_level_set("esp_http_client", ESP_LOG_INFO);
    s_ready = true;
    ESP_LOGI(TAG, "network service ready");
    return MOS_NET_OK;
}

bool mos_net_ready(void) { return s_ready; }

const char* mos_net_err_str(mos_net_err_t err) {
    switch (err) {
        case MOS_NET_OK:
            return "ok";
        case MOS_NET_ERR_ARG:
            return "bad-argument";
        case MOS_NET_ERR_STATE:
            return "wrong-state";
        case MOS_NET_ERR_NO_MEM:
            return "no-memory";
        case MOS_NET_ERR_NO_WIFI:
            return "no-wifi";
        case MOS_NET_ERR_DNS:
            return "dns";
        case MOS_NET_ERR_CONNECT:
            return "connect";
        case MOS_NET_ERR_TLS:
            return "tls";
        case MOS_NET_ERR_TIMEOUT:
            return "timeout";
        case MOS_NET_ERR_HTTP:
            return "http-status";
        case MOS_NET_ERR_AUTH:
            return "auth-rejected";
        case MOS_NET_ERR_TOO_LARGE:
            return "too-large";
        case MOS_NET_ERR_ABORTED:
            return "aborted";
        case MOS_NET_ERR_IO:
            return "io";
        case MOS_NET_ERR_DENIED:
            return "denied";
        case MOS_NET_ERR_TOO_MANY_REDIRECTS:
            return "too-many-redirects";
        case MOS_NET_ERR_UNSUPPORTED_CONTENT:
            return "unsupported-content";
        case MOS_NET_ERR_CANCELLED:
            return "cancelled";
    }
    return "unknown";
}
