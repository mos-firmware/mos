/* Pure civil-time math for the services component (W28).
 *
 * No ESP-IDF, no libc time functions: host_test/run.sh exercises this file
 * directly, and the firmware uses the same code for the RTC and the clock
 * formatter. Epoch is UTC seconds since 1970-01-01; timezone offsets are
 * minutes east of UTC (UTC+8 = +480). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int32_t year;    /* 1970..2099 */
    int32_t month;   /* 1..12 */
    int32_t day;     /* 1..31 */
    int32_t hour;    /* 0..23 */
    int32_t minute;  /* 0..59 */
    int32_t second;  /* 0..59 */
    int32_t weekday; /* 0 = Sunday .. 6 = Saturday */
} mos_datetime_t;

int32_t mos_time_days_in_month(int32_t year, int32_t month);

/* Returns false for out-of-range fields (1970..2099), including Feb 30. */
bool mos_time_from_civil(int32_t year, int32_t month, int32_t day, int32_t hour, int32_t minute,
                         int32_t second, int64_t* out_epoch);
/* Returns false when epoch_utc <= 0 (the "clock not set" sentinel). */
bool mos_time_to_civil(int64_t epoch_utc, int32_t tz_offset_min, mos_datetime_t* out);
/* "HH:MM" (24h) or "h:MM" (12h, no AM/PM suffix, matching the shell status
 * bar). epoch <= 0 writes "--:--" and returns false. Needs 6 bytes. */
bool mos_time_format_clock(int64_t epoch_utc, int32_t tz_offset_min, bool clock24, char* out,
                           uint32_t max_bytes);

#ifdef __cplusplus
}
#endif
