#include "../mos_cell_policy.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>
int main() {
    assert(mos_cell_policy_data_usable(true, true, true, 1, true));
    assert(mos_cell_policy_data_usable(true, true, true, 5, true));
    /* Disconnected event with a cached address must remain offline. */
    assert(!mos_cell_policy_data_usable(true, false, true, 1, true));
    assert(!mos_cell_policy_data_usable(true, true, true, 1, false));
    assert(!mos_cell_policy_data_usable(true, true, false, 1, true));
    assert(!mos_cell_policy_data_usable(false, true, true, 1, true));
    for (int reg : {0, 2, 3, 4, -1})
        assert(!mos_cell_policy_data_usable(true, true, true, reg, true));
    puts("live cellular link eligibility: 11 checks PASS");
}
