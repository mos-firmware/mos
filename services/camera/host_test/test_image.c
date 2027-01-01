/* Host tests for the local image/document pipeline (pure C, no ESP-IDF).
 * Hardware capture, SD mounting and the PDF viewer need the device; everything
 * here is the arithmetic that decides whether those save something readable. */
#define _GNU_SOURCE /* memmem for PDFs that contain binary streams */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "camera_image.h"

static int g_fail;

static void check(bool ok, const char* what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        ++g_fail;
    } else {
        printf("ok: %s\n", what);
    }
}

/* A 640x480 RGB565 big-endian frame with a text-like cross on white. */
static uint8_t* frame(void) {
    uint8_t* raw = malloc(640 * 480 * 2);
    if (!raw) return NULL;
    memset(raw, 0xff, 640 * 480 * 2);
    for (int y = 100; y < 400; ++y) {
        for (int x = 300; x < 302; ++x) {
            raw[2 * (y * 640 + x)] = 0;
            raw[2 * (y * 640 + x) + 1] = 0;
        }
    }
    for (int y = 300; y < 302; ++y) {
        for (int x = 100; x < 400; ++x) {
            raw[2 * (y * 640 + x)] = 0;
            raw[2 * (y * 640 + x) + 1] = 0;
        }
    }
    return raw;
}

static long file_size(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

static char* slurp(const char* path, long* len) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char* data = malloc((size_t)n + 1);
    if (data && fread(data, 1, (size_t)n, f) != (size_t)n) {
        free(data);
        data = NULL;
    }
    fclose(f);
    if (data) {
        data[n] = '\0';
        *len = n;
    }
    return data;
}

int main(void) {
    const char* base = getenv("TMPDIR");
    if (!base || !base[0]) base = "/tmp";
    char dir[300];
    snprintf(dir, sizeof(dir), "%s/mos-camera-test.XXXXXX", base);
    if (!mkdtemp(dir)) {
        printf("FAIL: temp dir\n");
        return 1;
    }
    char bmp[600], pbm1[600], pbm2[600], pdf[600], bad[600];
    snprintf(bmp, sizeof(bmp), "%s/photo.bmp", dir);
    snprintf(pbm1, sizeof(pbm1), "%s/page-1.pbm", dir);
    snprintf(pbm2, sizeof(pbm2), "%s/page-2.pbm", dir);
    snprintf(pdf, sizeof(pdf), "%s/scan.pdf", dir);
    snprintf(bad, sizeof(bad), "%s/bad.pbm", dir);

    uint8_t* raw = frame();
    check(raw != NULL, "test frame allocated");
    if (!raw) return 1;

    /* gray conversion */
    cam_image gray = {0};
    check(cam_gray(raw, &gray) == 0 && gray.w == 640 && gray.h == 480 && gray.pixels,
          "gray conversion is 640x480");
    check(gray.pixels && gray.pixels[320 * 640 + 300] == 0 && gray.pixels[50 * 640 + 50] == 255,
          "gray keeps the line black and the page white");
    check(cam_gray(NULL, &gray) != 0, "gray rejects NULL input");

    /* adaptive scan + crop + rotation */
    cam_image view = {0};
    int none[4] = {0, 0, 0, 0};
    check(cam_scan(&gray, &view, none, 0, 12) == 0 && view.w == 640 && view.h == 480,
          "scan keeps the source size");
    check(view.pixels && view.pixels[320 * 640 + 300] == 0 && view.pixels[50 * 640 + 50] == 255,
          "scan binarises the line and the page");
    cam_image rotated = {0};
    check(cam_scan(&gray, &rotated, none, 1, 12) == 0 && rotated.w == 480 && rotated.h == 640,
          "rotation swaps the output dimensions");
    check(rotated.pixels && rotated.pixels[300 * 480 + 179] == 0 &&
              rotated.pixels[10 * 480 + 10] == 255,
          "rotation moves the line to the expected pixel");
    cam_image cropped = {0};
    int margins[4] = {10, 10, 0, 0};
    check(cam_scan(&gray, &cropped, margins, 0, 12) == 0 && cropped.w == 512 &&
              cropped.h == 480,
          "margins crop both sides");
    int bad_margins[4] = {40, 0, 0, 0};
    check(cam_scan(&gray, &cropped, bad_margins, 0, 12) != 0, "out-of-range margins rejected");

    /* photo (colour) save + load */
    check(cam_save_bmp(bmp, raw) == 0 && file_size(bmp) == 54 + 640 * 480 * 3,
          "BMP export has the expected size");
    cam_image loaded = {0};
    check(cam_load(bmp, &loaded) == 0 && loaded.w == 640 && loaded.h == 480,
          "BMP loads back as 640x480");
    check(loaded.pixels && loaded.pixels[50 * 640 + 50] == 255 &&
              loaded.pixels[320 * 640 + 300] == 0,
          "BMP round-trip keeps black and white");
    check(cam_save_bmp(bmp, raw) != 0, "BMP export never overwrites a photo");

    /* scan pages + PDF */
    check(cam_save_pbm(pbm1, &view) == 0, "PBM page 1 saved");
    check(cam_save_pbm(pbm2, &cropped) == 0, "PBM page 2 saved");
    cam_image page = {0};
    check(cam_load(pbm1, &page) == 0 && page.w == 640 && page.h == 480 &&
              memcmp(page.pixels, view.pixels, 640 * 480) == 0,
          "PBM round-trip is bit exact");
    const char* pages[2] = {pbm1, pbm2};
    check(cam_pdf(pdf, pages, 2) == 0, "2-page PDF exported");
    long pdf_len = 0;
    char* pdf_data = slurp(pdf, &pdf_len);
    check(pdf_data && strncmp(pdf_data, "%PDF-1.4", 8) == 0, "PDF header");
    check(pdf_data && strstr(pdf_data, "/Count 2") != NULL, "PDF page count");
    check(pdf_data && memmem(pdf_data, (size_t)pdf_len, "%%EOF", 5) != NULL, "PDF trailer");
    long scale_w = 0, scale_h = 0;
    const char* cm =
        pdf_data ? memmem(pdf_data, (size_t)pdf_len, "q ", 2) : NULL;
    check(cm && sscanf(cm, "q %ld 0 0 %ld", &scale_w, &scale_h) == 2 && scale_w > 0 &&
              scale_h > 0,
          "PDF page matrix has a real size (no %f dependency)");
    long before = file_size(pdf);
    check(cam_pdf(pdf, pages, 2) != 0 && file_size(pdf) == before, "PDF export never overwrites");
    check(cam_pdf(pdf, pages, 17) != 0, "PDF rejects more than 16 pages");
    free(pdf_data);

    /* malformed removable media */
    FILE* f = fopen(bad, "wb");
    if (f) {
        fputs("P4\n700 100\n", f);
        fclose(f);
    }
    cam_image rejected = {0};
    check(cam_load(bad, &rejected) != 0 && rejected.pixels == NULL,
          "oversized PBM header rejected without allocating");
    check(cam_load("/tmp/mos-camera-test-missing.bmp", &rejected) != 0, "missing file rejected");

    free(raw);
    free(gray.pixels);
    free(view.pixels);
    free(rotated.pixels);
    free(cropped.pixels);
    free(loaded.pixels);
    free(page.pixels);

    if (g_fail) {
        printf("%d check(s) failed\n", g_fail);
        return 1;
    }
    printf("all camera image checks passed\n");
    return 0;
}
