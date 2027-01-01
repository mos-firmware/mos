#pragma once
/* Pure cellular lifecycle/retry policy shared by the service and host tests.
 * No ESP-IDF headers so services/cellular/host_test can compile it with cc. */
#include <stdbool.h>
#include <stdint.h>

#include "mos_cellular.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_CELL_RETRY_BASE_MS 60000u
#define MOS_CELL_RETRY_CAP_MS (15u * 60u * 1000u)

/* The data path may run only when the net service requested cellular, the
 * user switch is on, and the probe did not say Wi-Fi only. Unknown hardware
 * is still eligible so the worker can probe/start; absent never starts. */
bool mos_cell_policy_want(bool net_requested, bool enabled, mos_cell_presence_t presence);

/* Transient failures get a backed-off restart. No SIM, denied registration,
 * absent hardware and link-down are sticky/terminal: no retry loop offline. */
bool mos_cell_policy_retryable(mos_cell_reason_t reason);

/* Exponential backoff: 60s, 120s, 240s, 480s, then 900s cap. */
uint32_t mos_cell_policy_retry_delay_ms(int failures);

typedef enum {
    MOS_CELL_TICK_NONE = 0,
    MOS_CELL_TICK_START,   /* no modem object yet: start now */
    MOS_CELL_TICK_RESTART, /* retry deadline reached: tear down, then start */
} mos_cell_tick_t;

/* One worker-tick decision. retry_at_us == 0 with retry_scheduled == false
 * means no retry is armed. now_us is esp_timer_get_time(). */
mos_cell_tick_t mos_cell_policy_tick(bool want, mos_cell_presence_t presence,
                                     bool modem_running, bool retry_scheduled,
                                     int64_t retry_at_us, int64_t now_us);

/* True when a link state or IP address transition must reach the net service. */
bool mos_cell_policy_link_changed(bool was_up, bool is_up, const char* old_ip,
                                  const char* new_ip);

/* Cached IP alone cannot resurrect a disconnected or unregistered modem. */
bool mos_cell_policy_data_usable(bool wanted, bool observed_connected, bool sim_ready,
                                  int registration, bool live_address);

#ifdef __cplusplus
}
#endif
