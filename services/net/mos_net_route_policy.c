#include "mos_net_route_policy.h"

mos_net_link_t mos_net_policy_route(mos_net_mode_t mode, bool wifi_up, bool cell_up) {
    switch (mode) {
        case MOS_NET_MODE_WIFI:
            return wifi_up ? MOS_NET_LINK_WIFI : MOS_NET_LINK_NONE;
        case MOS_NET_MODE_CELLULAR:
            return cell_up ? MOS_NET_LINK_CELLULAR : MOS_NET_LINK_NONE;
        case MOS_NET_MODE_AUTO:
        default:
            if (wifi_up) {
                return MOS_NET_LINK_WIFI;
            }
            return cell_up ? MOS_NET_LINK_CELLULAR : MOS_NET_LINK_NONE;
    }
}

bool mos_net_policy_mode_allowed(mos_net_mode_t mode, mos_cell_presence_t presence) {
    if (mode != MOS_NET_MODE_AUTO && mode != MOS_NET_MODE_WIFI &&
        mode != MOS_NET_MODE_CELLULAR) {
        return false;
    }
    if (mode == MOS_NET_MODE_CELLULAR && presence == MOS_CELL_PRESENCE_ABSENT) {
        return false;
    }
    return true;
}

mos_net_cell_cmd_t mos_net_policy_cell_cmd(mos_net_mode_t mode,
                                           mos_cell_presence_t presence) {
    switch (mode) {
        case MOS_NET_MODE_WIFI:
            return MOS_NET_CELL_STOP;
        case MOS_NET_MODE_AUTO:
        case MOS_NET_MODE_CELLULAR:
            return presence == MOS_CELL_PRESENCE_ABSENT ? MOS_NET_CELL_NONE
                                                        : MOS_NET_CELL_START;
        default:
            return MOS_NET_CELL_NONE;
    }
}

bool mos_net_policy_connect_wifi(mos_net_mode_t mode) {
    return mode == MOS_NET_MODE_AUTO || mode == MOS_NET_MODE_WIFI;
}

mos_net_mode_t mos_net_policy_effective_mode(mos_net_mode_t mode, mos_cell_presence_t presence) {
    return mode == MOS_NET_MODE_CELLULAR && presence == MOS_CELL_PRESENCE_ABSENT
        ? MOS_NET_MODE_AUTO : mode;
}
