#pragma once
/* Public local-date/time snapshot service contract (P1-09).
 *
 * Native service and runtime use mos_svc_time_snapshot()/mos_time_snapshot_build();
 * host harnesses, the mock host and the simulator share the same pure builder
 * (mos_time_snapshot.c) so they never duplicate civil math or app code.
 *
 * Range policy: valid local dates are Gregorian years 1970..2099. A UTC epoch
 * <= 0 is the "clock unset" sentinel. Positive epochs whose local date (UTC +
 * clamped offset) falls outside the supported range, or would overflow, return
 * valid=0 with zero date fields; the raw UTC/offset are still reported.
 * The builder never uses libc localtime/mktime or mutates process TZ. */
#include <stdint.h>

#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Pure owned-snapshot builder. Caller initializes out with struct_size =
 * sizeof(*out) and version = MOS_LOCAL_TIME_SNAPSHOT_VERSION and passes out_size
 * = sizeof(*out). NULL/short/size mismatch returns MOS_ERR_INVALID; wrong
 * version returns MOS_ERR_UNSUPPORTED. The caller buffer is untouched on error.
 * offset_min is clamped to -840..840. No process TZ side effects. */
mos_result_t mos_time_snapshot_build(int64_t utc_epoch, int32_t offset_min,
                                     mos_local_time_snapshot_t* out, uint32_t out_size);

/* Native service query: samples UTC and the persisted/clamped locale offset
 * once, then fills the snapshot. Same validation/untouched-on-error contract. */
mos_result_t mos_svc_time_snapshot(mos_local_time_snapshot_t* out, uint32_t out_size);

#ifdef __cplusplus
}
#endif
