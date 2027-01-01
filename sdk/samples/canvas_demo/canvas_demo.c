/*
 * canvas_demo — exercises the ABI drawing surface on a real 1-bit canvas.
 *
 * Everything visible is drawn by the app: frame, text (via text_measure and
 * canvas_text), a bar chart, a polyline and a hatch block. A tap anywhere on
 * the canvas redraws with one more marker, so touch routing is visible too.
 *
 * Freestanding: no libc, no LVGL, no math library. Only mos_api.h.
 */
#include "mos_api.h"

static const struct mos_api* api;
static void* canvas;
static const void* font_title;
static const void* font_body;
static int32_t cw;
static int32_t ch;
static int32_t taps;

/* 0..100, sixteen columns. Hand-written so the demo needs no data files. */
static const uint8_t k_bars[16] = {18, 34, 52, 78, 96, 88, 63, 41,
                                   29, 47, 70, 91, 74, 55, 38, 22};

static void Itoa(char* out, int32_t value) {
    char digits[12];
    int32_t n = 0;
    if (value < 0) {
        *out++ = '-';
        value = -value;
    }
    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value > 0 && n < (int32_t)sizeof(digits));
    while (n > 0) {
        *out++ = digits[--n];
    }
    *out = '\0';
}

static void Append(char* out, int32_t* at, const char* text) {
    while (*text) {
        out[(*at)++] = *text++;
    }
    out[*at] = '\0';
}

static void Draw(void) {
    void* host = api->host_context;
    api->canvas_clear(host, canvas, 255);

    /* frame */
    mos_rect_t frame = {6, 6, cw - 12, ch - 12};
    api->canvas_rect(host, canvas, frame, 0, 2, false);
    mos_rect_t inner = {14, 14, cw - 28, ch - 28};
    api->canvas_rect(host, canvas, inner, 0, 1, false);

    /* title */
    int32_t tw = 0, th = 0;
    api->text_measure(host, font_title, "Canvas", cw, &tw, &th);
    api->canvas_text(host, canvas, font_title, 28, 24, "Canvas", 0);
    api->canvas_text(host, canvas, font_body, 28, 24 + th + 6, "1-bit drawing, no LVGL in the app", 0);

    /* axis + bars */
    const int32_t chart_x = 36;
    const int32_t chart_y = 190;
    const int32_t chart_w = cw - 96;
    const int32_t chart_h = 250;
    api->canvas_line(host, canvas, chart_x, chart_y + chart_h, chart_x + chart_w, chart_y + chart_h, 0);
    api->canvas_line(host, canvas, chart_x, chart_y, chart_x, chart_y + chart_h, 0);

    const int32_t slots = 16;
    const int32_t gap = 10;
    int32_t bar_w = (chart_w - gap * (slots + 1)) / slots;
    if (bar_w < 4) {
        bar_w = 4;
    }
    for (int32_t i = 0; i < slots; ++i) {
        int32_t h = (chart_h - 12) * k_bars[i] / 100;
        mos_rect_t bar = {chart_x + gap + i * (bar_w + gap), chart_y + chart_h - h, bar_w, h};
        api->canvas_rect(host, canvas, bar, 0, 1, true);
    }

    /* polyline: the same values, 1 px, to show stroke work */
    int32_t px = 0, py = 0;
    for (int32_t i = 0; i < slots; ++i) {
        int32_t x = chart_x + gap + i * (bar_w + gap) + bar_w / 2;
        int32_t y = chart_y + chart_h - (chart_h - 12) * k_bars[i] / 100;
        if (i > 0) {
            api->canvas_line(host, canvas, px, py, x, y, 0);
        }
        px = x;
        py = y;
    }

    /* hatch block: dense lines prove clip-free 1-bit filling */
    mos_rect_t hatch = {36, chart_y + chart_h + 34, 200, 120};
    api->canvas_rect(host, canvas, hatch, 0, 1, false);
    for (int32_t d = -hatch.h; d < hatch.w; d += 6) {
        int32_t x0 = hatch.x + (d < 0 ? 0 : d);
        int32_t y0 = hatch.y + (d < 0 ? -d : 0);
        int32_t x1 = hatch.x + (d + hatch.h < hatch.w ? d + hatch.h : hatch.w);
        int32_t y1 = hatch.y + (d + hatch.h < hatch.w ? hatch.h : hatch.w - d);
        if (y1 < hatch.y) {
            y1 = hatch.y;
        }
        api->canvas_line(host, canvas, x0, y0, x1, y1, 0);
    }

    /* key: text + filled sample */
    mos_rect_t swatch = {260, hatch.y + 12, 60, 36};
    api->canvas_rect(host, canvas, swatch, 0, 2, true);
    api->canvas_text(host, canvas, font_body, 336, hatch.y + 4, "filled / stroked", 0);
    api->canvas_text(host, canvas, font_body, 336, hatch.y + 44, "tap the canvas to", 0);
    api->canvas_text(host, canvas, font_body, 336, hatch.y + 74, "redraw", 0);

    /* tap counter + a marker that moves with every tap */
    char line[48];
    int32_t at = 0;
    Append(line, &at, "taps: ");
    Itoa(line + at, taps);
    api->canvas_text(host, canvas, font_body, 36, ch - 76, line, 0);

    if (taps > 0) {
        int32_t mx = 36 + (taps * 37) % (cw - 120);
        int32_t my = ch - 110;
        mos_rect_t marker = {mx, my, 24, 24};
        api->canvas_rect(host, canvas, marker, 0, 2, true);
    }

    api->canvas_commit(host, canvas);
}

static void OnCanvas(void* widget, mos_event_t event, void* data, void* context) {
    (void)widget;
    (void)context;
    if (event != MOS_EVENT_TOUCH) {
        return;
    }
    /* ABI 2.1: the event carries the phase, so a tap counts once on UP. */
    const mos_touch_event_t* touch = (const mos_touch_event_t*)data;
    if (touch != NULL && touch->phase == MOS_TOUCH_UP) {
        ++taps;
    }
    Draw();
}

int mos_app_main(int argc, char** argv) {
    if (argc != 1 || argv == NULL || argv[0] == NULL) {
        return 1;
    }
    api = (const struct mos_api*)argv[0];
    if (api->abi_version != MOS_ABI_VERSION || !MOS_HAS_FIELD(api, canvas_blit) ||
        (api->caps & (MOS_CAP_CANVAS | MOS_CAP_FONTS)) != (MOS_CAP_CANVAS | MOS_CAP_FONTS)) {
        return 2;
    }

    void* host = api->host_context;
    void* root = api->root(host);

    font_title = api->font_load(host, NULL, 34);
    font_body = api->font_load(host, NULL, 20);

    mos_rect_t header = {16, 16, api->width - 32, 28};
    api->label(host, root, header, "Canvas demo");

    mos_rect_t rect = {0, 56, api->width, api->height - 72};
    canvas = api->canvas(host, root, rect, OnCanvas, NULL);
    if (canvas == NULL) {
        return 3;
    }
    cw = rect.w;
    ch = rect.h;
    Draw();
    return 0;
}
