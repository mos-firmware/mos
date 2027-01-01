#pragma once
/* Site view: a web page laid out from its own HTML and CSS, approximated for
 * a 1-bit panel. Uses the eBrowser parser, DOM and CSS cascade; the flow
 * layout here replaces eb_layout_compute, which does not wrap text.
 *
 * Two steps on two threads:
 *   mos_web_site_build()  - fetch worker: HTML + <style> CSS -> styled ops.
 *                           Pure C, no LVGL.
 *   mos_web_site_layout() - UI thread: ops -> positioned items and pages,
 *                           measured with the caller's fonts.
 * All storage is one PSRAM allocation; the DOM and stylesheet are freed
 * before build returns. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mos_web_site mos_web_site_t;

mos_web_site_t* mos_web_site_create(void);
void mos_web_site_destroy(mos_web_site_t* site);

/* Resolve href against base into out. Returns MOS_WEB_SITE_LINK_*. */
enum { MOS_WEB_SITE_LINK_OK = 0, MOS_WEB_SITE_LINK_DENIED = 1, MOS_WEB_SITE_LINK_INVALID = 2 };
typedef int (*mos_web_site_resolve_fn)(void* ctx, const char* base, const char* href,
                                       char* out, size_t cap);

/* Replace the site's content with html. Returns false when nothing could be
 * built (no memory). mos_web_site_truncated() reports a page cut short by a
 * node, op or text budget. */
bool mos_web_site_build(mos_web_site_t* site, const char* html, size_t len, const char* base_url,
                        mos_web_site_resolve_fn resolve, void* resolve_ctx);

typedef struct {
    int px;          /* nominal pixel size */
    int line_height; /* lv_font_get_line_height() */
    int base_line;   /* lv_font_t.base_line: descent below the baseline */
} mos_web_site_font_t;

/* Width in pixels of len bytes of text in fonts[font]. */
typedef int (*mos_web_site_measure_fn)(void* ctx, int font, const char* text, size_t len);

/* Lay out the built page for a body width x page_height. fonts are sorted by
 * px ascending. Safe to call again (for a new width) without rebuilding. */
void mos_web_site_layout(mos_web_site_t* site, int width, int page_height,
                         const mos_web_site_font_t* fonts, int font_count,
                         mos_web_site_measure_fn measure, void* measure_ctx);

enum {
    MOS_WEB_SITE_TEXT,  /* text run: font, text, flags, link */
    MOS_WEB_SITE_FILL,  /* solid box: black, or white with INVERT */
    MOS_WEB_SITE_FRAME, /* 1 px outline (border, form control) */
    MOS_WEB_SITE_RULE,  /* horizontal line */
};
enum {
    MOS_WEB_SITE_UNDERLINE = 1 << 0,
    MOS_WEB_SITE_STRIKE = 1 << 1,
    MOS_WEB_SITE_INVERT = 1 << 2, /* white text / white fill / white rule */
};

typedef struct {
    uint8_t kind, font, flags;
    int16_t x, w;
    int32_t y, h;
    uint32_t text;
    uint16_t len;
    int16_t link; /* -1: none */
} mos_web_site_item_t;

int mos_web_site_item_count(const mos_web_site_t* site);
const mos_web_site_item_t* mos_web_site_item(const mos_web_site_t* site, int index);
const char* mos_web_site_text(const mos_web_site_t* site, const mos_web_site_item_t* item);

/* Links: url is NULL unless status is MOS_WEB_SITE_LINK_OK. */
int mos_web_site_link_status(const mos_web_site_t* site, int link);
const char* mos_web_site_link_url(const mos_web_site_t* site, int link);

/* Pages: items with y in [top, next top) belong to a page. Text and rules
 * never straddle a page end; fills and frames may, and are clipped. */
int mos_web_site_page_count(const mos_web_site_t* site);
int32_t mos_web_site_page_top(const mos_web_site_t* site, int page);
int32_t mos_web_site_page_bottom(const mos_web_site_t* site, int page);

const char* mos_web_site_title(const mos_web_site_t* site);
bool mos_web_site_truncated(const mos_web_site_t* site);

#ifdef __cplusplus
}
#endif
