/* Host tests for the pure local-date/time snapshot builder (P1-09).
 * No ESP-IDF, no libc timezone/TZ calls. */
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mos_time_core.h"
#include "mos_time_snapshot.h"

static int g_failures;

#define CHECK(cond, detail)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAIL %s:%d: %s: %s\n", __FILE__, __LINE__, detail, #cond);      \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

static void snap_init(mos_local_time_snapshot_t* s) {
    memset(s, 0, sizeof(*s));
    s->struct_size = (uint32_t)sizeof(*s);
    s->version = MOS_LOCAL_TIME_SNAPSHOT_VERSION;
}

static mos_result_t build(int64_t utc, int32_t offset, mos_local_time_snapshot_t* out) {
    snap_init(out);
    return mos_time_snapshot_build(utc, offset, out, (uint32_t)sizeof(*out));
}

static bool fields_are(const mos_local_time_snapshot_t* s, int32_t y, int32_t mo, int32_t d,
                       int32_t h, int32_t mi, int32_t se, int32_t wd) {
    return s->valid == 1 && s->year == y && s->month == mo && s->day == d &&
           s->hour == h && s->minute == mi && s->second == se && s->weekday == wd;
}

static bool date_fields_zero(const mos_local_time_snapshot_t* s) {
    return s->year == 0 && s->month == 0 && s->day == 0 && s->hour == 0 &&
           s->minute == 0 && s->second == 0 && s->weekday == 0;
}

static void test_known_offsets(void) {
    const int64_t new_year_2026 = 1767225600LL; /* 2026-01-01T00:00:00Z */
    mos_local_time_snapshot_t s;

    CHECK(build(new_year_2026, 0, &s) == MOS_OK &&
              fields_are(&s, 2026, 1, 1, 0, 0, 0, 4),
          "UTC new year 2026");
    CHECK(s.utc_epoch == new_year_2026 && s.offset_min == 0, "UTC echo");

    CHECK(build(new_year_2026, 480, &s) == MOS_OK &&
              fields_are(&s, 2026, 1, 1, 8, 0, 0, 4),
          "UTC+8 new year");
    CHECK(build(new_year_2026, -300, &s) == MOS_OK &&
              fields_are(&s, 2025, 12, 31, 19, 0, 0, 3),
          "UTC-5 previous day/year");
    CHECK(build(new_year_2026, 330, &s) == MOS_OK &&
              fields_are(&s, 2026, 1, 1, 5, 30, 0, 4),
          "UTC+5:30");

    /* Local midnight/year boundary: 2025-12-31T23:30:00Z + 60 min. */
    CHECK(build(1767223800LL, 60, &s) == MOS_OK &&
              fields_are(&s, 2026, 1, 1, 0, 30, 0, 4),
          "offset crosses year boundary");

    /* Leap day 2024-02-29T12:34:56Z, plus offsets crossing Feb/Mar. */
    const int64_t leap = 1709210096LL;
    CHECK(build(leap, 0, &s) == MOS_OK && fields_are(&s, 2024, 2, 29, 12, 34, 56, 4),
          "UTC leap day");
    CHECK(build(leap, 840, &s) == MOS_OK && fields_are(&s, 2024, 3, 1, 2, 34, 56, 5),
          "leap day +14h crosses month");
    CHECK(build(leap, -840, &s) == MOS_OK && fields_are(&s, 2024, 2, 28, 22, 34, 56, 3),
          "leap day -14h crosses back");
}

static void test_clamp_and_range(void) {
    const int64_t new_year_2026 = 1767225600LL;
    mos_local_time_snapshot_t s;

    CHECK(build(new_year_2026, 2000, &s) == MOS_OK && s.offset_min == 840 &&
              fields_are(&s, 2026, 1, 1, 14, 0, 0, 4),
          "+offset clamps to +840");
    CHECK(build(new_year_2026, -2000, &s) == MOS_OK && s.offset_min == -840 &&
              fields_are(&s, 2025, 12, 31, 10, 0, 0, 3),
          "-offset clamps to -840");

    /* Unset/invalid clock sentinels: valid=0, zero fields, no invented today. */
    CHECK(build(0, 480, &s) == MOS_OK && s.valid == 0 && s.utc_epoch == 0 &&
              s.offset_min == 480 && date_fields_zero(&s),
          "epoch 0 unset sentinel");
    CHECK(build(-1, 480, &s) == MOS_OK && s.valid == 0 && s.utc_epoch == 0 &&
              s.offset_min == 480 && date_fields_zero(&s),
          "negative epoch unset sentinel");
    CHECK(build(1800, -60, &s) == MOS_OK && s.valid == 0 && s.utc_epoch == 1800 &&
              s.offset_min == -60 && date_fields_zero(&s),
          "local date before 1970 rejected");
    CHECK(build(1, 0, &s) == MOS_OK && fields_are(&s, 1970, 1, 1, 0, 0, 1, 4),
          "earliest positive epoch valid at 1970 lower bound");

    int64_t local_max = 0;
    CHECK(mos_time_from_civil(2099, 12, 31, 23, 59, 59, &local_max),
          "upper-range epoch helper");
    CHECK(build(local_max, 0, &s) == MOS_OK &&
              fields_are(&s, 2099, 12, 31, 23, 59, 59, 4),
          "2099 upper boundary valid");
    CHECK(build(local_max + 1, 0, &s) == MOS_OK && s.valid == 0 &&
              s.utc_epoch == local_max + 1 && date_fields_zero(&s),
          "2100 local date out of range rejected");

    /* Offset-aware upper bound: UTC may be later/earlier than local_max, but
     * the resulting local date must stay in range. */
    CHECK(build(local_max + 50400, -840, &s) == MOS_OK &&
              fields_are(&s, 2099, 12, 31, 23, 59, 59, 4),
          "max UTC with -840 still in local range");
    CHECK(build(local_max + 50401, -840, &s) == MOS_OK && s.valid == 0 &&
              date_fields_zero(&s),
          "one second beyond upper range rejected");
    CHECK(build(local_max - 50400, 840, &s) == MOS_OK &&
              fields_are(&s, 2099, 12, 31, 23, 59, 59, 4),
          "max UTC with +840 still in local range");
    CHECK(build(local_max - 50399, 840, &s) == MOS_OK && s.valid == 0 &&
              date_fields_zero(&s),
          "one second beyond +840 upper range rejected");

    /* Extreme epochs never overflow or invoke UB. */
    CHECK(build(INT64_MAX, 840, &s) == MOS_OK && s.valid == 0 &&
              s.utc_epoch == INT64_MAX && s.offset_min == 840 && date_fields_zero(&s),
          "INT64_MAX guarded");
    CHECK(build(INT64_MAX, -840, &s) == MOS_OK && s.valid == 0 && date_fields_zero(&s),
          "INT64_MAX with negative offset guarded");
    CHECK(build(INT64_MIN, -2000, &s) == MOS_OK && s.valid == 0 && s.utc_epoch == 0 &&
              s.offset_min == -840 && date_fields_zero(&s),
          "INT64_MIN guarded");
}

static void test_validation(void) {
    mos_local_time_snapshot_t s;

    snap_init(&s);
    s.version = 99;
    s.year = 1234;
    s.valid = 9;
    CHECK(mos_time_snapshot_build(1767225600LL, 0, &s, (uint32_t)sizeof(s)) ==
              MOS_ERR_UNSUPPORTED,
          "wrong version rejected");
    CHECK(s.version == 99 && s.year == 1234 && s.valid == 9 &&
              s.struct_size == (uint32_t)sizeof(s),
          "version error touched output");

    snap_init(&s);
    s.year = 4321;
    CHECK(mos_time_snapshot_build(1767225600LL, 0, &s, 8) == MOS_ERR_INVALID,
          "short out_size rejected");
    CHECK(s.year == 4321 && s.version == MOS_LOCAL_TIME_SNAPSHOT_VERSION &&
              s.struct_size == (uint32_t)sizeof(s),
          "short error touched output");

    CHECK(mos_time_snapshot_build(1767225600LL, 0, NULL, (uint32_t)sizeof(s)) ==
              MOS_ERR_INVALID,
          "NULL output rejected");

    snap_init(&s);
    s.struct_size = 0;
    s.year = 555;
    CHECK(mos_time_snapshot_build(1767225600LL, 0, &s, (uint32_t)sizeof(s)) ==
              MOS_ERR_INVALID,
          "struct_size mismatch rejected");
    CHECK(s.year == 555 && s.struct_size == 0, "struct_size error touched output");

    snap_init(&s);
    s.year = 777;
    CHECK(mos_time_snapshot_build(1767225600LL, 0, &s, (uint32_t)sizeof(s) + 8) ==
              MOS_ERR_INVALID,
          "oversized out_size rejected");
    CHECK(s.year == 777, "oversized error touched output");
}

int main(void) {
    test_known_offsets();
    test_clamp_and_range();
    test_validation();
    if (g_failures != 0) {
        printf("%d time snapshot test(s) failed\n", g_failures);
        return 1;
    }
    printf("time snapshot host tests: OK\n");
    return 0;
}
