#pragma once
/* Pure interface-selection policy shared by mos_net_cell.c and host tests.
 * No ESP-IDF headers (host_test includes mos_net.h + mos_cellular.h only). */
#include <stdbool.h>

#include "mos_cellular.h"
#include "mos_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Exactly one default route, or NONE when neither interface is usable. */
mos_net_link_t mos_net_policy_route(mos_net_mode_t mode, bool wifi_up, bool cell_up);

/* Cellular mode is refused only once the probe says the unit is Wi-Fi only;
 * unknown/present hardware is allowed. */
bool mos_net_policy_mode_allowed(mos_net_mode_t mode, mos_cell_presence_t presence);

typedef enum {
    MOS_NET_CELL_NONE = 0, /* leave the modem as-is (absent hardware) */
    MOS_NET_CELL_START,    /* request the cellular data path */
    MOS_NET_CELL_STOP,     /* mode=wifi: full CFUN=0 radio off */
} mos_net_cell_cmd_t;

/* What applying a mode asks the cellular service to do. */
mos_net_cell_cmd_t mos_net_policy_cell_cmd(mos_net_mode_t mode,
                                           mos_cell_presence_t presence);

/* auto and wifi join stored Wi-Fi; cellular disconnects the station. */
bool mos_net_policy_connect_wifi(mos_net_mode_t mode);

/* Re-evaluate after asynchronous hardware detection as well as at boot. */
mos_net_mode_t mos_net_policy_effective_mode(mos_net_mode_t mode, mos_cell_presence_t presence);

#ifdef __cplusplus
}
#endif
