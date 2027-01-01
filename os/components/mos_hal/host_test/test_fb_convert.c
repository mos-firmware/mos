/* Host test for the UI(1-bit portrait) -> EPDiy(native 4-bpp landscape)
 * conversion. Build and run on any host with a C compiler:
 *
 *   gcc -O2 -Wall -Wextra -I os/components/mos_hal/include \
 *       os/components/mos_hal/host_test/test_fb_convert.c \
 *       os/components/mos_hal/mos_fb_convert.c -o /tmp/t && /tmp/t
 *
 * The reference below is a direct clone of epdiy's epd_draw_pixel() applied in
 * the vendor UI's logical->physical mapping, so the test pins the HAL to the
 * vendor's actual pixel convention rather than to my reading of it.
 */
#include <stdio.h>
#include <string.h>

#include "mos_fb_convert.h"

#define UI_W 684
#define UI_H 1216
#define UI_STRIDE 88
#define NATIVE_W 1216
#define NATIVE_H 684

static uint8_t ui[UI_STRIDE * UI_H];
static uint8_t native[NATIVE_W / 2 * NATIVE_H];
static uint8_t reference[NATIVE_W / 2 * NATIVE_H];

static int failures;

static void expect(int cond, const char* what) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        ++failures;
    } else {
        printf("ok:   %s\n", what);
    }
}

/* epdiy epd_draw_pixel(): x even -> low nibble, x odd -> high nibble. */
static void ref_set(int x, int y, uint8_t color) {
    uint8_t* p = &reference[y * (NATIVE_W / 2) + x / 2];
    if (x % 2) {
        *p = (uint8_t)((*p & 0x0F) | (color & 0xF0));
    } else {
        *p = (uint8_t)((*p & 0xF0) | (color >> 4));
    }
}

/* Logical (portrait) pixel -> native landscape pixel, vendor mapping:
 * native_x = y_l, native_y = 683 - x_l. */
static void ref_build(void) {
    memset(reference, 0x00, sizeof(reference));
    for (int y_l = 0; y_l < UI_H; ++y_l) {
        for (int x_l = 0; x_l < UI_W; ++x_l) {
            const int bit = (ui[(size_t)y_l * UI_STRIDE + (size_t)(x_l >> 3)] >> (7 - (x_l & 7))) & 1;
            ref_set(y_l, UI_W - 1 - x_l, bit ? 0xF0 : 0x00);
        }
    }
}

static void fill_ui(uint32_t seed) {
    for (size_t i = 0; i < sizeof(ui); ++i) {
        seed = seed * 1664525u + 1013904223u;
        ui[i] = (uint8_t)(seed >> 24);
    }
}

static void clear_ui(uint8_t value) {
    memset(ui, value, sizeof(ui));
}

/* nibble at native (x,y) */
static uint8_t native_nibble(const uint8_t* buf, int x, int y) {
    const uint8_t b = buf[(size_t)y * (NATIVE_W / 2) + (size_t)(x / 2)];
    return (uint8_t)((x % 2) ? (b >> 4) : (b & 0x0F));
}

static void check_all_nibbles(uint8_t value, const char* what) {
    int ok = 1;
    for (size_t i = 0; i < sizeof(native); ++i) {
        if (native[i] != value) {
            ok = 0;
            break;
        }
    }
    expect(ok, what);
}

static void check_full_pattern(uint32_t seed, const char* what) {
    fill_ui(seed);
    ref_build();
    mos_fb_convert_i1(native, NATIVE_W, NATIVE_H, ui, UI_W, UI_H, UI_STRIDE);
    expect(memcmp(native, reference, sizeof(native)) == 0, what);
}

int main(void) {
    /* 1) Uniform frames. */
    clear_ui(0xFF);
    mos_fb_convert_i1(native, NATIVE_W, NATIVE_H, ui, UI_W, UI_H, UI_STRIDE);
    check_all_nibbles(0xFF, "white UI -> all-white native");

    clear_ui(0x00);
    mos_fb_convert_i1(native, NATIVE_W, NATIVE_H, ui, UI_W, UI_H, UI_STRIDE);
    check_all_nibbles(0x00, "black UI -> all-black native");

    /* 2) Corners pin the rotation/orientation. */
    clear_ui(0xFF);
    ui[0] &= (uint8_t)~(0x80u >> 0); /* UI (0,0) black */
    const int last_byte = (UI_W - 1) >> 3;
    ui[(size_t)(UI_H - 1) * UI_STRIDE + (size_t)last_byte] &= (uint8_t)~(0x80u >> ((UI_W - 1) & 7));
    mos_fb_convert_i1(native, NATIVE_W, NATIVE_H, ui, UI_W, UI_H, UI_STRIDE);
    expect(native_nibble(native, 0, UI_W - 1) == 0x0, "UI (0,0) -> native (0,683) black");
    expect(native_nibble(native, UI_H - 1, 0) == 0x0, "UI (683,1215) -> native (1215,0) black");
    expect(native_nibble(native, 1, UI_W - 1) == 0xF, "right neighbour stays white");

    /* 3) Padding bits past ui_w are ignored: 684 px leaves 4 spare bits in the
     * last byte (and two unused bytes at stride 88). */
    clear_ui(0x00);
    for (int y = 0; y < UI_H; ++y) {
        ui[(size_t)y * UI_STRIDE + (size_t)(UI_W >> 3)] |= 0x0F; /* pixels 684..687 */
        ui[(size_t)y * UI_STRIDE + (size_t)(UI_W >> 3) + 1] = 0xFF;
        ui[(size_t)y * UI_STRIDE + (size_t)(UI_W >> 3) + 2] = 0xFF;
    }
    mos_fb_convert_i1(native, NATIVE_W, NATIVE_H, ui, UI_W, UI_H, UI_STRIDE);
    check_all_nibbles(0x00, "stride padding bits are ignored");

    /* 4) Random full-frame equivalence with the vendor pixel convention. */
    check_full_pattern(0x12345678u, "random pattern #1 matches reference");
    check_full_pattern(0xDEADBEEFu, "random pattern #2 matches reference");

    /* 5) Row-range conversion: after changing some UI rows, converting only
     * those rows must give the same buffer as a full conversion. Odd and even
     * edges, single rows and the last row are all covered. */
    static const int32_t ranges[][2] = {{0, 0}, {1, 1}, {37, 290}, {511, 512}, {1100, 1215}, {1215, 1215}};
    for (size_t r = 0; r < sizeof(ranges) / sizeof(ranges[0]); ++r) {
        fill_ui(0xC0FFEEu + (uint32_t)r);
        mos_fb_convert_i1(native, NATIVE_W, NATIVE_H, ui, UI_W, UI_H, UI_STRIDE);
        uint32_t seed = 0xBADC0DEu + (uint32_t)r;
        for (int32_t y = ranges[r][0]; y <= ranges[r][1]; ++y) {
            for (int b = 0; b < UI_STRIDE; ++b) {
                seed = seed * 1664525u + 1013904223u;
                ui[(size_t)y * UI_STRIDE + (size_t)b] = (uint8_t)(seed >> 24);
            }
        }
        mos_fb_convert_i1_rows(native, NATIVE_W, NATIVE_H, ui, UI_W, UI_H, UI_STRIDE, ranges[r][0], ranges[r][1]);
        mos_fb_convert_i1(reference, NATIVE_W, NATIVE_H, ui, UI_W, UI_H, UI_STRIDE);
        char what[64];
        snprintf(what, sizeof(what), "rows %d..%d update matches full", (int)ranges[r][0], (int)ranges[r][1]);
        expect(memcmp(native, reference, sizeof(native)) == 0, what);
    }

    if (failures == 0) {
        printf("PASS: framebuffer conversion matches vendor mapping\n");
        return 0;
    }
    printf("%d check(s) failed\n", failures);
    return 1;
}
