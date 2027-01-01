/* Standalone SDK-only compile/self-check fixture (P1-09).
 *
 * Uses only the copied sdk tree: mos_api.h + mos_time_math.h. No OS sources,
 * no libc. Maintainer can compile/run it from a copied SDK:
 *   cc -I <sdk>/include -DMOS_LOCAL_TIME_SDK_FIXTURE_MAIN \
 *      <sdk>/samples/local_time/sdk_only_fixture.c -o /tmp/time_math_fixture
 *   /tmp/time_math_fixture
 * When compiled into the sample app without the macro, it contributes a plain
 * non-static helper function and no entry point. */
#include <stdbool.h>
#include <stdint.h>

#include "mos_api.h"
#include "mos_time_math.h"

int mos_local_time_sdk_fixture_check(void) {
    int64_t epoch = 0;
    if (!mos_time_math_from_civil(2026, 1, 1, 0, 0, 0, &epoch) ||
        epoch != 1767225600LL) {
        return 1;
    }
    mos_time_math_datetime_t dt = {0};
    if (!mos_time_math_to_civil(epoch, -300, &dt) || dt.year != 2025 ||
        dt.month != 12 || dt.day != 31 || dt.hour != 19 || dt.minute != 0 ||
        dt.second != 0 || dt.weekday != 3) {
        return 2;
    }
    if (!mos_time_math_from_civil(2024, 2, 29, 12, 34, 56, &epoch) ||
        epoch != 1709210096LL) {
        return 3;
    }
    if (!mos_time_math_to_civil(epoch, 840, &dt) || dt.year != 2024 ||
        dt.month != 3 || dt.day != 1 || dt.hour != 2 || dt.minute != 34 ||
        dt.second != 56 || dt.weekday != 5) {
        return 4;
    }

    mos_local_time_snapshot_t snap = {0};
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_LOCAL_TIME_SNAPSHOT_VERSION;
    if (mos_time_math_build_snapshot(1767225600LL, 480, &snap,
                                     (uint32_t)sizeof(snap)) != MOS_OK ||
        snap.struct_size != (uint32_t)sizeof(snap) ||
        snap.version != MOS_LOCAL_TIME_SNAPSHOT_VERSION || snap.valid != 1 ||
        snap.offset_min != 480 || snap.utc_epoch != 1767225600LL ||
        snap.year != 2026 || snap.month != 1 || snap.day != 1 ||
        snap.hour != 8 || snap.minute != 0 || snap.second != 0 ||
        snap.weekday != 4) {
        return 5;
    }

    mos_local_time_snapshot_t clamp = {0};
    clamp.struct_size = (uint32_t)sizeof(clamp);
    clamp.version = MOS_LOCAL_TIME_SNAPSHOT_VERSION;
    if (mos_time_math_build_snapshot(1767225600LL, -2000, &clamp,
                                     (uint32_t)sizeof(clamp)) != MOS_OK ||
        clamp.offset_min != -840 || clamp.valid != 1 || clamp.year != 2025 ||
        clamp.month != 12 || clamp.day != 31 || clamp.hour != 10 ||
        clamp.weekday != 3) {
        return 6;
    }

    mos_local_time_snapshot_t unset = {0};
    unset.struct_size = (uint32_t)sizeof(unset);
    unset.version = MOS_LOCAL_TIME_SNAPSHOT_VERSION;
    if (mos_time_math_build_snapshot(0, 480, &unset, (uint32_t)sizeof(unset)) !=
            MOS_OK ||
        unset.valid != 0 || unset.utc_epoch != 0 || unset.offset_min != 480 ||
        unset.year != 0 || unset.month != 0 || unset.day != 0 ||
        unset.hour != 0 || unset.minute != 0 || unset.second != 0 ||
        unset.weekday != 0) {
        return 7;
    }

    mos_local_time_snapshot_t bad = {0};
    bad.struct_size = (uint32_t)sizeof(bad);
    bad.version = 99;
    bad.year = 1234;
    if (mos_time_math_build_snapshot(1767225600LL, 0, &bad,
                                     (uint32_t)sizeof(bad)) !=
            MOS_ERR_UNSUPPORTED ||
        bad.year != 1234 || bad.version != 99) {
        return 8;
    }
    return 0;
}

#ifdef MOS_LOCAL_TIME_SDK_FIXTURE_MAIN
int main(void) {
    return mos_local_time_sdk_fixture_check();
}
#endif
