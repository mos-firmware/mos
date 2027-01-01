/* Native thin wrapper for the shared portable local-time snapshot math (P1-09).
 * The single civil/snapshot implementation is sdk/include/mos_time_math.h. */
#include <stdint.h>

#include "mos_api.h"
#include "mos_time_snapshot.h"
#include "mos_time_math.h"

mos_result_t mos_time_snapshot_build(int64_t utc_epoch, int32_t offset_min,
                                     mos_local_time_snapshot_t* out, uint32_t out_size) {
    return mos_time_math_build_snapshot(utc_epoch, offset_min, out, out_size);
}
