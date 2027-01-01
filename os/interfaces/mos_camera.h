/* 470-only synchronous capture. Worker task only; never call under the UI lock.
 * On success caller owns 640*480*2 RGB565 big-endian bytes; free() when done.
 * Sensor/controller are stopped before return. No vendor cloud dependency.
 */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int mos_camera_capture(uint8_t** rgb565);
#ifdef __cplusplus
}
#endif
