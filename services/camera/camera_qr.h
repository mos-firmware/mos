#pragma once
#include <stdbool.h>
#include "camera_image.h"

#define CAM_QR_TEXT_CAPACITY 4096
typedef struct {
    char text[CAM_QR_TEXT_CAPACITY + 1];
    bool binary;      /* non-UTF-8/control-containing payload displayed as hex */
    bool truncated;   /* display limit, never silently present a partial code */
} cam_qr_result;

/* Worker only. 0 = decoded, 1 = no readable code, -1 = invalid image/no memory.
 * Reads the original grayscale, never the dithered display image. First readable
 * code wins; tries mirrored and inverted symbols. No network or storage access.
 */
int cam_qr_decode(const cam_image* image, cam_qr_result* result);
