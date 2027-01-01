/* Host tests for cellular lifecycle/retry policy (no ESP-IDF).
 * Covers enable/disable restart decisions, no-SIM/Wi-Fi-only no-retry rules,
 * backoff schedule, retry ticks and link loss/recovery notification. */
#include <cstdio>
#include <cstring>

#include "../mos_cell_policy.h"

static int failures;

static void check(bool ok, const char* what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        ++failures;
    }
}

int main(void) {
    /* Want: net request + user switch + presence. */
    check(!mos_cell_policy_want(false, true, MOS_CELL_PRESENCE_PRESENT),
          "no net request -> no want");
    check(!mos_cell_policy_want(true, false, MOS_CELL_PRESENCE_PRESENT),
          "user switch off -> no want even after net start");
    check(!mos_cell_policy_want(true, true, MOS_CELL_PRESENCE_ABSENT),
          "Wi-Fi-only hardware never wants cellular");
    check(mos_cell_policy_want(true, true, MOS_CELL_PRESENCE_PRESENT),
          "present hardware + net request + switch -> want");
    check(mos_cell_policy_want(true, true, MOS_CELL_PRESENCE_UNKNOWN),
          "unknown hardware is still eligible for probe/start");

    /* Retry only transient failures; no offline loops for SIM/denied/absent. */
    check(mos_cell_policy_retryable(MOS_CELL_ERR_INIT), "init failure retries");
    check(mos_cell_policy_retryable(MOS_CELL_ERR_REG_TIMEOUT), "reg timeout retries");
    check(mos_cell_policy_retryable(MOS_CELL_ERR_HANDSHAKE), "handshake retries");
    check(!mos_cell_policy_retryable(MOS_CELL_ERR_SIM), "no SIM is not retried");
    check(!mos_cell_policy_retryable(MOS_CELL_ERR_REG_DENIED), "denied registration is not retried");
    check(!mos_cell_policy_retryable(MOS_CELL_ERR_NOT_DETECTED), "absent modem is not retried");
    check(!mos_cell_policy_retryable(MOS_CELL_ERR_DATA), "data drop is not a retry loop");

    /* Backoff: 1, 2, 4, 8 min then 15 min cap. */
    check(mos_cell_policy_retry_delay_ms(0) == 60000u, "failure 0 clamps to 60 s");
    check(mos_cell_policy_retry_delay_ms(1) == 60000u, "1st retry 60 s");
    check(mos_cell_policy_retry_delay_ms(2) == 120000u, "2nd retry 120 s");
    check(mos_cell_policy_retry_delay_ms(3) == 240000u, "3rd retry 240 s");
    check(mos_cell_policy_retry_delay_ms(4) == 480000u, "4th retry 480 s");
    check(mos_cell_policy_retry_delay_ms(5) == 900000u, "5th retry capped at 15 min");
    check(mos_cell_policy_retry_delay_ms(60) == 900000u, "large count capped at 15 min");

    /* Worker tick: start once, restart only when a retry deadline is due. */
    check(mos_cell_policy_tick(false, MOS_CELL_PRESENCE_PRESENT, false, false, 0, 1000) ==
              MOS_CELL_TICK_NONE,
          "disabled service never starts");
    check(mos_cell_policy_tick(true, MOS_CELL_PRESENCE_ABSENT, false, false, 0, 1000) ==
              MOS_CELL_TICK_NONE,
          "absent hardware never starts");
    check(mos_cell_policy_tick(true, MOS_CELL_PRESENCE_UNKNOWN, false, false, 0, 1000) ==
              MOS_CELL_TICK_NONE,
          "unknown hardware does not skip the probe to StartModem");
    check(mos_cell_policy_tick(true, MOS_CELL_PRESENCE_PRESENT, false, false, 0, 1000) ==
              MOS_CELL_TICK_START,
          "present + wanted + no modem -> start");
    check(mos_cell_policy_tick(true, MOS_CELL_PRESENCE_PRESENT, false, true, 2000, 1000) ==
              MOS_CELL_TICK_NONE,
          "armed retry not due yet -> wait");
    check(mos_cell_policy_tick(true, MOS_CELL_PRESENCE_PRESENT, false, true, 2000, 2000) ==
              MOS_CELL_TICK_START,
          "due retry with no modem -> start");
    check(mos_cell_policy_tick(true, MOS_CELL_PRESENCE_PRESENT, true, false, 0, 1000) ==
              MOS_CELL_TICK_NONE,
          "mounted modem with no retry pending -> idle");
    check(mos_cell_policy_tick(true, MOS_CELL_PRESENCE_PRESENT, true, true, 2000, 1000) ==
              MOS_CELL_TICK_NONE,
          "mounted modem waits for retry deadline");
    check(mos_cell_policy_tick(true, MOS_CELL_PRESENCE_PRESENT, true, true, 2000, 2000) ==
              MOS_CELL_TICK_RESTART,
          "due retry with mounted modem -> teardown + start");
    check(mos_cell_policy_tick(false, MOS_CELL_PRESENCE_PRESENT, true, true, 2000, 2000) ==
              MOS_CELL_TICK_NONE,
          "disabled service cancels pending restart");

    /* Link transitions: notify on loss, gain and IP change, not on steady state. */
    check(mos_cell_policy_link_changed(false, true, "", "10.0.0.2"), "gain notifies");
    check(mos_cell_policy_link_changed(true, false, "10.0.0.2", ""), "loss notifies");
    check(mos_cell_policy_link_changed(true, true, "10.0.0.2", "10.0.0.9"), "new IP notifies");
    check(!mos_cell_policy_link_changed(true, true, "10.0.0.2", "10.0.0.2"), "same link is quiet");
    check(!mos_cell_policy_link_changed(false, false, "", ""), "still down is quiet");
    check(mos_cell_policy_link_changed(true, true, "10.0.0.2", nullptr), "NULL ip treated as empty");

    if (failures == 0) {
        printf("cell policy tests: OK\n");
        return 0;
    }
    printf("cell policy tests: %d failure(s)\n", failures);
    return 1;
}
