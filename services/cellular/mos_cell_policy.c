#include "mos_cell_policy.h"

#include <string.h>

bool mos_cell_policy_want(bool net_requested, bool enabled, mos_cell_presence_t presence) {
    return net_requested && enabled && presence != MOS_CELL_PRESENCE_ABSENT;
}

bool mos_cell_policy_retryable(mos_cell_reason_t reason) {
    switch (reason) {
        case MOS_CELL_ERR_INIT:
        case MOS_CELL_ERR_HANDSHAKE:
        case MOS_CELL_ERR_REG_TIMEOUT:
            return true;
        default:
            return false;
    }
}

uint32_t mos_cell_policy_retry_delay_ms(int failures) {
    if (failures < 1) {
        failures = 1;
    }
    int shift = failures - 1;
    if (shift > 4) {
        shift = 4;
    }
    uint32_t delay = MOS_CELL_RETRY_BASE_MS << shift;
    if (delay > MOS_CELL_RETRY_CAP_MS) {
        delay = MOS_CELL_RETRY_CAP_MS;
    }
    return delay;
}

mos_cell_tick_t mos_cell_policy_tick(bool want, mos_cell_presence_t presence,
                                     bool modem_running, bool retry_scheduled,
                                     int64_t retry_at_us, int64_t now_us) {
    if (!want || presence != MOS_CELL_PRESENCE_PRESENT) {
        return MOS_CELL_TICK_NONE;
    }
    if (!modem_running) {
        if (!retry_scheduled || retry_at_us == 0 || now_us >= retry_at_us) {
            return MOS_CELL_TICK_START;
        }
        return MOS_CELL_TICK_NONE;
    }
    if (retry_scheduled && retry_at_us != 0 && now_us >= retry_at_us) {
        return MOS_CELL_TICK_RESTART;
    }
    return MOS_CELL_TICK_NONE;
}

bool mos_cell_policy_link_changed(bool was_up, bool is_up, const char* old_ip,
                                  const char* new_ip) {
    if (was_up != is_up) {
        return true;
    }
    if (!is_up) {
        return false;
    }
    const char* a = old_ip != NULL ? old_ip : "";
    const char* b = new_ip != NULL ? new_ip : "";
    return strcmp(a, b) != 0;
}

bool mos_cell_policy_data_usable(bool wanted, bool observed_connected, bool sim_ready,
                                  int registration, bool live_address) {
    return wanted && observed_connected && sim_ready && live_address &&
           (registration == 1 || registration == 5);
}
