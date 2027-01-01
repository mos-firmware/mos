/* Civil-time math wrappers for the services component (W28).
 *
 * The Gregorian arithmetic lives once in the portable SDK helper
 * sdk/include/mos_time_math.h. These wrappers retain the existing native
 * mos_time_core.h API and behavior (range 1970..2099, mos_datetime_t layout).
 * mos_time_format_clock stays native because it formats via snprintf. */
#include <stdio.h>

#include "mos_time_core.h"
#include "../../../sdk/include/mos_time_math.h"

int32_t mos_time_days_in_month(int32_t year, int32_t month) {
    return mos_time_math_days_in_month(year, month);
}

bool mos_time_from_civil(int32_t year, int32_t month, int32_t day, int32_t hour, int32_t minute,
                         int32_t second, int64_t* out_epoch) {
    return mos_time_math_from_civil(year, month, day, hour, minute, second, out_epoch);
}

bool mos_time_to_civil(int64_t epoch_utc, int32_t tz_offset_min, mos_datetime_t* out) {
    if (out == NULL) {
        return false;
    }
    mos_time_math_datetime_t math;
    if (!mos_time_math_to_civil(epoch_utc, tz_offset_min, &math)) {
        return false;
    }
    out->year = math.year;
    out->month = math.month;
    out->day = math.day;
    out->hour = math.hour;
    out->minute = math.minute;
    out->second = math.second;
    out->weekday = math.weekday;
    return true;
}

bool mos_time_format_clock(int64_t epoch_utc, int32_t tz_offset_min, bool clock24, char* out,
                           uint32_t max_bytes) {
    if (out == NULL || max_bytes < 6) {
        return false;
    }
    mos_datetime_t dt;
    if (!mos_time_to_civil(epoch_utc, tz_offset_min, &dt)) {
        snprintf(out, max_bytes, "--:--");
        return false;
    }
    if (clock24) {
        snprintf(out, max_bytes, "%02ld:%02ld", (long)dt.hour, (long)dt.minute);
    } else {
        int32_t hour = dt.hour % 12;
        if (hour == 0) {
            hour = 12;
        }
        snprintf(out, max_bytes, "%ld:%02ld", (long)hour, (long)dt.minute);
    }
    return true;
}
