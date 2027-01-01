#include "mos_net_route_policy.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    mos_net_mode_t mode = MOS_NET_MODE_CELLULAR;
    mode = mos_net_policy_effective_mode(mode, MOS_CELL_PRESENCE_UNKNOWN);
    assert(mode == MOS_NET_MODE_CELLULAR);
    mode = mos_net_policy_effective_mode(mode, MOS_CELL_PRESENCE_ABSENT);
    assert(mode == MOS_NET_MODE_AUTO);
    assert(mos_net_policy_connect_wifi(mode));
    assert(mos_net_policy_cell_cmd(mode, MOS_CELL_PRESENCE_ABSENT) == MOS_NET_CELL_NONE);
    assert(mos_net_policy_route(mode, true, false) == MOS_NET_LINK_WIFI);
    assert(mos_net_policy_effective_mode(MOS_NET_MODE_CELLULAR, MOS_CELL_PRESENCE_PRESENT) == MOS_NET_MODE_CELLULAR);
    assert(mos_net_policy_effective_mode(MOS_NET_MODE_WIFI, MOS_CELL_PRESENCE_ABSENT) == MOS_NET_MODE_WIFI);
    assert(mos_net_policy_effective_mode(MOS_NET_MODE_AUTO, MOS_CELL_PRESENCE_ABSENT) == MOS_NET_MODE_AUTO);
    puts("asynchronous Wi-Fi-only mode fallback: 8 checks PASS");
}
