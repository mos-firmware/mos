#pragma once
/* Pure Gregorian civil-time and local-time snapshot math (P1-09).
 *
 * Freestanding static-inline helper shared by native services, the SDK call
 * logger, the mock host and the simulator. No libc time functions, no process
 * TZ mutation, no private OS dependencies; only mos_api.h types. This is the
 * single implementation of the civil conversion arithmetic. */
#include <stdbool.h>
#include <stdint.h>

#include "mos_api.h"

#define MOS_TIME_MATH_YEAR_MIN 1970
#define MOS_TIME_MATH_YEAR_MAX 2099
#define MOS_TIME_MATH_TZ_MAX_MIN (14 * 60)

typedef struct {
    int32_t year;    /* 1970..2099 */
    int32_t month;   /* 1..12 */
    int32_t day;     /* 1..31 */
    int32_t hour;    /* 0..23 */
    int32_t minute;  /* 0..59 */
    int32_t second;  /* 0..59 */
    int32_t weekday; /* 0 = Sunday .. 6 = Saturday */
} mos_time_math_datetime_t;

/* Howard Hinnant's days_from_civil / civil_from_days, plus Gregorian helpers. */
static inline int64_t mos_time_math_floor_div(int64_t a, int64_t b) {
    int64_t q = a / b;
    const int64_t r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) {
        --q;
    }
    return q;
}

static inline int64_t mos_time_math_days_from_civil(int32_t year, int32_t month, int32_t day) {
    int32_t y = year - (month <= 2 ? 1 : 0);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;                          /* [0, 399] */
    const int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1; /* [0, 365] */
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy; /* [0, 146096] */
    return era * 146097 + doe - 719468;
}

static inline void mos_time_math_civil_from_days(int64_t z, int32_t* year, int32_t* month,
                                                 int32_t* day) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;                                     /* [0, 146096] */
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; /* [0, 399] */
    const int64_t y = yoe + era * 400;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);              /* [0, 365] */
    const int64_t mp = (5 * doy + 2) / 153;                                   /* [0, 11] */
    const int64_t d = doy - (153 * mp + 2) / 5 + 1;                           /* [1, 31] */
    const int64_t m = mp + (mp < 10 ? 3 : -9);                                /* [1, 12] */
    *year = (int32_t)(y + (m <= 2 ? 1 : 0));
    *month = (int32_t)m;
    *day = (int32_t)d;
}

static inline bool mos_time_math_is_leap(int32_t year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

static inline int32_t mos_time_math_days_in_month(int32_t year, int32_t month) {
    static const int32_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return 0;
    }
    if (month == 2 && mos_time_math_is_leap(year)) {
        return 29;
    }
    return days[month - 1];
}

static inline bool mos_time_math_from_civil(int32_t year, int32_t month, int32_t day,
                                            int32_t hour, int32_t minute, int32_t second,
                                            int64_t* out_epoch) {
    if (out_epoch == NULL || year < MOS_TIME_MATH_YEAR_MIN ||
        year > MOS_TIME_MATH_YEAR_MAX) {
        return false;
    }
    if (month < 1 || month > 12 || day < 1 ||
        day > mos_time_math_days_in_month(year, month)) {
        return false;
    }
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        return false;
    }
    const int64_t days = mos_time_math_days_from_civil(year, month, day);
    *out_epoch = days * 86400 + (int64_t)hour * 3600 + (int64_t)minute * 60 + second;
    return true;
}

static inline bool mos_time_math_to_civil(int64_t epoch_utc, int32_t tz_offset_min,
                                          mos_time_math_datetime_t* out) {
    if (out == NULL || epoch_utc <= 0) {
        return false;
    }
    const int64_t offset_sec = (int64_t)tz_offset_min * 60;
    const int64_t local_max =
        mos_time_math_days_from_civil(MOS_TIME_MATH_YEAR_MAX + 1, 1, 1) * 86400 - 1;
    /* Bounds are small even for INT32 offset inputs; reject before adding
     * or narrowing huge epochs in civil_from_days. */
    if (epoch_utc < -offset_sec || epoch_utc > local_max - offset_sec) {
        return false;
    }
    const int64_t local = epoch_utc + offset_sec;
    const int64_t days = mos_time_math_floor_div(local, 86400);
    const int64_t sod = local - days * 86400; /* always [0, 86399] */

    int32_t year = 0, month = 0, day = 0;
    mos_time_math_civil_from_days(days, &year, &month, &day);
    if (year < MOS_TIME_MATH_YEAR_MIN || year > MOS_TIME_MATH_YEAR_MAX) {
        return false;
    }

    mos_time_math_datetime_t dt;
    dt.year = year;
    dt.month = month;
    dt.day = day;
    dt.hour = (int32_t)(sod / 3600);
    dt.minute = (int32_t)((sod % 3600) / 60);
    dt.second = (int32_t)(sod % 60);
    /* 1970-01-01 was a Thursday (4). */
    int32_t weekday = (int32_t)((days + 4) % 7);
    if (weekday < 0) {
        weekday += 7;
    }
    dt.weekday = weekday;
    *out = dt;
    return true;
}

static inline int32_t mos_time_math_clamp_offset(int32_t minutes) {
    if (minutes > MOS_TIME_MATH_TZ_MAX_MIN) {
        return MOS_TIME_MATH_TZ_MAX_MIN;
    }
    if (minutes < -MOS_TIME_MATH_TZ_MAX_MIN) {
        return -MOS_TIME_MATH_TZ_MAX_MIN;
    }
    return minutes;
}

static inline mos_result_t mos_time_math_build_snapshot(
    int64_t utc_epoch, int32_t offset_min, mos_local_time_snapshot_t* out,
    uint32_t out_size) {
    if (out == NULL || out_size < (uint32_t)sizeof(mos_local_time_snapshot_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_LOCAL_TIME_SNAPSHOT_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_local_time_snapshot_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }

    mos_local_time_snapshot_t snap = {0};
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_LOCAL_TIME_SNAPSHOT_VERSION;
    snap.valid = 0;

    const int32_t offset = mos_time_math_clamp_offset(offset_min);
    snap.offset_min = offset;
    /* utc_epoch <= 0 is the unset sentinel; never invent a date for it. */
    snap.utc_epoch = utc_epoch > 0 ? utc_epoch : 0;

    int64_t local_max = 0;
    if (snap.utc_epoch > 0 &&
        mos_time_math_from_civil(MOS_TIME_MATH_YEAR_MAX, 12, 31, 23, 59, 59, &local_max)) {
        const int64_t offset_sec = (int64_t)offset * 60;
        /* Checked without overflow: local_max is ~4.1e9 and |offset_sec| <= 50400,
         * so local_max - offset_sec and -offset_sec are far from INT64 limits. */
        const int64_t max_utc = local_max - offset_sec;
        const bool above_min = offset_sec >= 0 || snap.utc_epoch >= -offset_sec;
        if (above_min && snap.utc_epoch <= max_utc) {
            mos_time_math_datetime_t dt;
            if (mos_time_math_to_civil(snap.utc_epoch, offset, &dt) &&
                dt.year >= MOS_TIME_MATH_YEAR_MIN && dt.year <= MOS_TIME_MATH_YEAR_MAX) {
                snap.valid = 1;
                snap.year = dt.year;
                snap.month = dt.month;
                snap.day = dt.day;
                snap.hour = dt.hour;
                snap.minute = dt.minute;
                snap.second = dt.second;
                snap.weekday = dt.weekday;
            }
        }
    }

    *out = snap;
    return MOS_OK;
}

/* Match native settings get_int: strict signed decimal int32, a 16-byte
 * storage read buffer (including NUL), invalid input defaults to UTC. */
static inline int32_t mos_time_math_parse_offset(const char* text) {
    if (text == NULL || text[0] == '\0') return 0;
    unsigned length = 0;
    while (text[length] != '\0') { if (++length >= 16) return 0; }
    const char* p = text;
    const bool negative = *p == '-';
    if (negative) ++p;
    if (*p == '\0') return 0;
    uint32_t value = 0;
    const uint32_t limit = negative ? 2147483648u : 2147483647u;
    for (; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return 0;
        const uint32_t digit = (uint32_t)(*p - '0');
        if (value > (limit - digit) / 10u) return 0;
        value = value * 10u + digit;
    }
    const int64_t signed_value = negative ? -(int64_t)value : (int64_t)value;
    return signed_value > 840 ? 840 : signed_value < -840 ? -840 : (int32_t)signed_value;
}
