# Mos network service: Wi-Fi station + HTTPS transport.
#
# No vendor UI and no LVGL here: this component only owns the radio, TLS and
# the small transport API in include/mos_net.h. Runtime/app callers use it from
# a worker task, never from the UI thread.

set(MOS_NET_OWN_SRCS
    "mos_net.c"
    "mos_net_wifi.c"
    "mos_net_cell.c"
    "mos_net_route_policy.c"
    "mos_net_http.c"
    "mos_net_probe.c"
    "mos_net_creds.c"
    "mos_net_redact.c"
    "mos_net_scan.c"
    "mos_net_url.c"
    "mos_net_cookie.c"
    "mos_net_fetch_policy.c"
    "mos_net_fetch_core.c"
    "mos_net_web.c"
)

idf_component_register(
    SRCS ${MOS_NET_OWN_SRCS}
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "."
    REQUIRES
        esp_wifi
        esp_netif
        esp_event
        esp_timer
        esp_http_client
        esp-tls
        lwip
        nvs_flash
    # The core secret store (components/runtime) is how Wi-Fi credentials are
    # kept; see mos_net_creds.c for slot ordering and REPORT.md for the layering
    # note. cellular: the route between Wi-Fi and the modem's netif lives here,
    # but its types stay out of the public header (runtime includes it).
    PRIV_REQUIRES
        runtime
        cellular
)

foreach(_src ${MOS_NET_OWN_SRCS})
    set_source_files_properties("${_src}" PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
endforeach()
