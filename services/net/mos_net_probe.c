/* Reachability state for the UI: "unreachable / token rejected / ok"
 *. The result is cached so the shell or the OpenCode app can
 * read it on the UI thread without touching the network. */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "esp_timer.h"

#include "mos_net.h"
#include "mos_net_internal.h"

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static mos_net_host_state_t s_host;
static mos_net_err_t s_error;
static int s_http_status;
static int32_t s_latency_ms;
static int64_t s_checked_at_ms;

int mos_net_status(mos_net_status_t* out) {
    if (out == NULL) {
        return MOS_NET_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));
    int rc = mos_net_wifi_status(&out->wifi);
    portENTER_CRITICAL(&s_lock);
    out->host = s_host;
    out->error = s_error;
    out->http_status = s_http_status;
    out->latency_ms = s_latency_ms;
    out->checked_at_ms = s_checked_at_ms;
    portEXIT_CRITICAL(&s_lock);
    return rc == MOS_NET_OK ? MOS_NET_OK : MOS_NET_ERR_STATE;
}

static mos_net_host_state_t host_state_for(mos_net_err_t err) {
    switch (err) {
        case MOS_NET_OK:
            return MOS_NET_HOST_OK;
        case MOS_NET_ERR_AUTH:
            return MOS_NET_HOST_AUTH_REJECTED;
        case MOS_NET_ERR_HTTP:
            return MOS_NET_HOST_HTTP_ERROR;
        case MOS_NET_ERR_NO_WIFI:
            return MOS_NET_HOST_NO_WIFI;
        default:
            return MOS_NET_HOST_UNREACHABLE;
    }
}

int mos_net_probe(const char* url, const char* headers_blob, uint32_t timeout_ms,
                  mos_net_status_t* out) {
    if (url == NULL) {
        return MOS_NET_ERR_ARG;
    }
    mos_net_http_result_t result;
    /* The probe only needs status and headers; the body is discarded by
     * passing no callback. */
    mos_net_err_t err = mos_net_http_request_ex("GET", url, headers_blob, NULL, 0, timeout_ms,
                                                NULL, NULL, &result);
    int64_t checked_at_ms = esp_timer_get_time() / 1000;
    portENTER_CRITICAL(&s_lock);
    s_host = host_state_for(err);
    s_error = err;
    s_http_status = result.status;
    s_latency_ms = result.elapsed_ms;
    s_checked_at_ms = checked_at_ms;
    portEXIT_CRITICAL(&s_lock);
    if (out != NULL) {
        mos_net_status(out);
    }
    return err;
}
