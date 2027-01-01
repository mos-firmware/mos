#pragma once
#include <stdint.h>
#include <stddef.h>
typedef struct { int w,h; uint8_t* pixels; } cam_image;
/* Functions return 0 on success; images are owned by caller (free pixels). */
int cam_gray(const uint8_t* rgb, cam_image* out);
int cam_scan(const cam_image* src, cam_image* out, const int margins[4], int rotate, int contrast);
int cam_save_bmp(const char* path, const uint8_t* rgb);
int cam_save_pbm(const char* path, const cam_image* image);
int cam_load(const char* path, cam_image* out);
/* Atomically create a PDF with 1..16 previously saved PBM pages. */
int cam_pdf(const char* path, const char* const* pages, int count);
