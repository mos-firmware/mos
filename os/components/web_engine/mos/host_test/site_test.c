/* Host check for mos_web_site: builds and lays out HTML files with a fixed
 * width font model. Run under ASan/UBSan:
 *   ./run.sh page1.html page2.html ...
 * Prints op/item/page counts and timings; exit 1 on a failed build. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mos_web_site.h"

static int measure(void* ctx, int font, const char* text, size_t len) {
    (void)ctx;
    (void)text;
    static const int advance[] = {8, 10, 12, 14, 18};
    return (int)len * advance[font];
}

static int resolve(void* ctx, const char* base, const char* href, char* out, size_t cap) {
    (void)ctx;
    if (!strncmp(href, "javascript:", 11)) return MOS_WEB_SITE_LINK_DENIED;
    snprintf(out, cap, "%s|%s", base, href);
    return MOS_WEB_SITE_LINK_OK;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main(int argc, char** argv) {
    static const mos_web_site_font_t fonts[] = {
        {16, 18, 4}, {20, 23, 5}, {24, 28, 6}, {28, 33, 7}, {36, 42, 9}};
    mos_web_site_t* site = mos_web_site_create();
    if (!site) return 1;
    int fails = 0;
    for (int a = 1; a < argc; a++) {
        FILE* f = fopen(argv[a], "rb");
        if (!f) { perror(argv[a]); fails++; continue; }
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > (1 << 20)) n = 1 << 20; /* the fetch cap */
        char* html = malloc((size_t)n + 1);
        size_t got = fread(html, 1, (size_t)n, f);
        fclose(f);
        double t0 = now_ms();
        bool ok = mos_web_site_build(site, html, got, "https://example.com/", resolve, NULL);
        double t1 = now_ms();
        mos_web_site_layout(site, 620, 700, fonts, 5, measure, NULL);
        double t2 = now_ms();
        int items = mos_web_site_item_count(site), text = 0;
        for (int i = 0; i < items; i++)
            if (mos_web_site_item(site, i)->kind == MOS_WEB_SITE_TEXT) text++;
        printf("%-28s %7zu B  build %s %6.1f ms  layout %6.1f ms  items %5d (text %5d)  pages %3d%s  title \"%.40s\"\n",
               argv[a], got, ok ? "ok" : "FAIL", t1 - t0, t2 - t1, items, text,
               mos_web_site_page_count(site), mos_web_site_truncated(site) ? " truncated" : "",
               mos_web_site_title(site));
        if (getenv("SITE_DUMP")) {
            for (int i = 0; i < items && i < atoi(getenv("SITE_DUMP")); i++) {
                const mos_web_site_item_t* it = mos_web_site_item(site, i);
                if (it->kind != MOS_WEB_SITE_TEXT) continue;
                printf("  y=%5d x=%3d f=%d %c%c |%.*s|\n", (int)it->y, it->x, it->font,
                       it->link >= 0 ? 'L' : ' ', it->flags & MOS_WEB_SITE_INVERT ? 'I' : ' ',
                       it->len, mos_web_site_text(site, it));
            }
        }
        if (!ok) fails++;
        free(html);
    }
    mos_web_site_destroy(site);
    return fails ? 1 : 0;
}
