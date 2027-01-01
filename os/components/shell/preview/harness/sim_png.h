/*
 * Minimal PNG writer for 1-bit frames. No zlib, no libpng: the IDAT stream
 * uses stored (uncompressed) deflate blocks, which is enough for review
 * screenshots (684x1216 1-bit -> ~106 KB per file).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bits: rows of `stride` bytes, MSB first, 1 = white, 0 = black.
 * Writes a grayscale (bit depth 1, colour type 0) PNG. */
bool sim_png_write_i1(const char* path, const uint8_t* bits, int32_t width, int32_t height,
                      int32_t stride);

#ifdef __cplusplus
}
#endif
