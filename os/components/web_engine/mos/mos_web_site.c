/* Site view: build (worker) and flow layout (UI). See mos_web_site.h. */
#include "mos_web_site.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "eBrowser/css_parser.h"
#include "eBrowser/dom.h"
#include "eBrowser/html_parser.h"
#include "eBrowser/platform.h"

#define SITE_OPS_MAX 16384
#define SITE_POOL_MAX (512 * 1024)
#define SITE_LINKS_MAX 1024
#define SITE_ITEMS_MAX 16384
#define SITE_PAGES_MAX 512
#define SITE_DEPTH_MAX 256
#define SITE_NODES_MAX 12000 /* ~100 B each plus text: a few MB of PSRAM at most */
#define SITE_CSS_MAX (128 * 1024)
#define SITE_COLS_MAX 8
#define SITE_URL_MAX 768
#define LAYOUT_DEPTH_MAX 64
#define LINE_FRAGS_MAX 96
#define LINE_GAP 4
#define COL_GAP 12
#define COL_MIN 90
#define BOX_PAD 6 /* inside a form-control outline, each side */

enum { OP_BLOCK, OP_END, OP_TEXT, OP_BREAK, OP_RULE, OP_TABLE, OP_ROW, OP_CELL, OP_NONE = 0xff };
enum {
    F_UNDERLINE = 1 << 0,
    F_STRIKE = 1 << 1,
    F_INVERT = 1 << 2, /* text, or a fill, is on a dark background */
    F_FILL = 1 << 3,   /* block paints its background */
    F_FRAME = 1 << 4,  /* block has a border */
    F_PRE = 1 << 5,
    F_BOXED = 1 << 6, /* form control: outline around the text */
};
#define F_INHERITED (F_UNDERLINE | F_STRIKE | F_INVERT | F_PRE | F_BOXED)

typedef struct {
    uint8_t kind, font, flags, align;
    int16_t link;
    int16_t mt, mb, ml, mr, pt, pb, pl, pr;
    uint32_t text, len;
    uint8_t cols, col, span;
    uint8_t weight[SITE_COLS_MAX];
} op_t;

typedef struct {
    uint32_t url;
    uint8_t status;
} link_t;

typedef struct {
    const eb_dom_node_t* node;
    int next;
    eb_computed_style_t style;
    int16_t link;
    uint8_t flags, opened;
    uint8_t list; /* this ol/ul's list style, 0 when not a list */
    int counter;  /* ol: next number; tr: next column */
} frame_t;

typedef struct {
    int x, w;
    uint8_t kind, align;
    bool dark;    /* background under this context is black */
    bool columns; /* table/row laid out in columns */
    int fill, frame;
    int32_t top;
    int16_t pb, mb;
    int colx[SITE_COLS_MAX], colw[SITE_COLS_MAX];
    int cols;
    int32_t row_top, row_bottom;
} lctx_t;

typedef struct {
    uint8_t font, flags;
    int16_t link;
    uint32_t op, text, len;
    int x, w;
} frag_t;

struct mos_web_site {
    op_t ops[SITE_OPS_MAX];
    uint32_t op_count;
    char pool[SITE_POOL_MAX];
    uint32_t pool_len;
    link_t links[SITE_LINKS_MAX];
    uint32_t link_count;
    mos_web_site_item_t items[SITE_ITEMS_MAX];
    uint32_t item_count;
    int32_t page_top[SITE_PAGES_MAX + 1];
    int page_count;
    char title[128];
    bool truncated;

    /* build scratch */
    frame_t frames[SITE_DEPTH_MAX];
    bool space; /* whitespace seen since the last text */
    eb_stylesheet_t* sheet;
    const char* base;
    mos_web_site_resolve_fn resolve;
    void* resolve_ctx;
    char url[SITE_URL_MAX];

    /* layout scratch */
    lctx_t ctx[LAYOUT_DEPTH_MAX];
    int depth;
    int overflow; /* blocks opened past LAYOUT_DEPTH_MAX: flow in the parent */
    frag_t frags[LINE_FRAGS_MAX];
    int nfrag, line_w;
    bool line_space;
    int32_t y, pending;
    const mos_web_site_font_t* fonts;
    int font_count;
    int space_w[16];
    mos_web_site_measure_fn measure;
    void* measure_ctx;
};

mos_web_site_t* mos_web_site_create(void) {
    mos_web_site_t* s = eb_platform_alloc(sizeof(*s));
    if (s) memset(s, 0, sizeof(*s));
    return s;
}

void mos_web_site_destroy(mos_web_site_t* site) { eb_platform_free(site); }

/* ------------------------------------------------------------------ CSS -- */

static bool ci_prefix(const char* s, size_t n, const char* lit) {
    size_t l = strlen(lit);
    return n >= l && strncasecmp(s, lit, l) == 0;
}

static const char* ci_find(const char* s, size_t n, const char* lit) {
    size_t l = strlen(lit);
    for (size_t i = 0; i + l <= n; i++)
        if (strncasecmp(s + i, lit, l) == 0) return s + i;
    return NULL;
}

/* Concatenated <style> contents with comments removed. */
static size_t collect_styles(const char* h, size_t n, char* out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i + 7 < n; i++) {
        if (h[i] != '<' || !ci_prefix(h + i + 1, n - i - 1, "style")) continue;
        char c = h[i + 6];
        if (c != '>' && !isspace((unsigned char)c)) continue;
        const char* gt = memchr(h + i, '>', n - i);
        if (!gt) break;
        size_t start = (size_t)(gt - h) + 1;
        const char* end = ci_find(h + start, n - start, "</style");
        size_t stop = end ? (size_t)(end - h) : n;
        for (size_t j = start; j < stop && o + 2 < cap; j++) {
            if (h[j] == '/' && j + 1 < stop && h[j + 1] == '*') {
                const char* close = ci_find(h + j + 2, stop - j - 2, "*/");
                j = close ? (size_t)(close - h) + 1 : stop;
                continue;
            }
            out[o++] = h[j];
        }
        if (o + 2 < cap) out[o++] = '\n';
        i = stop;
    }
    out[o] = 0;
    return o;
}

/* CSS length to whole px. pct_base 0 rejects percentages. */
static bool css_px(const char* v, int pct_base, int* out) {
    while (isspace((unsigned char)*v)) v++;
    if (strncasecmp(v, "auto", 4) == 0) { *out = 0; return true; }
    char* end;
    double d = strtod(v, &end);
    if (end == v) return false;
    if (strncasecmp(end, "px", 2) == 0 || *end == 0 || isspace((unsigned char)*end)) {
    } else if (strncasecmp(end, "rem", 3) == 0 || strncasecmp(end, "em", 2) == 0) d *= 16;
    else if (strncasecmp(end, "pt", 2) == 0) d = d * 4 / 3;
    else if (*end == '%') {
        if (!pct_base) return false;
        d = d * pct_base / 100;
    } else return false;
    *out = (int)(d + (d < 0 ? -0.5 : 0.5));
    return true;
}

static int css_keyword_size(const char* v) {
    static const struct { const char* k; int px; } sizes[] = {
        {"xx-small", 9}, {"x-small", 10}, {"small", 13}, {"medium", 16}, {"large", 18},
        {"x-large", 24}, {"xx-large", 32}, {"smaller", 13}, {"larger", 19}, {NULL, 0}};
    for (int i = 0; sizes[i].k; i++)
        if (strcasecmp(v, sizes[i].k) == 0) return sizes[i].px;
    return 0;
}

static void decl_put(char* out, size_t cap, size_t* o, const char* name, const char* value) {
    int n = snprintf(out + *o, cap - *o, "%s:%s;", name, value);
    if (n > 0 && *o + (size_t)n < cap) *o += (size_t)n;
    else out[*o] = 0;
}

static void decl_px(char* out, size_t cap, size_t* o, const char* name, int px) {
    char v[16];
    snprintf(v, sizeof(v), "%dpx", px);
    decl_put(out, cap, o, name, v);
}

/* Keep only the declarations the site view renders, in a form the eBrowser
 * parser reads: lengths in px, shorthands expanded, !important dropped. */
static size_t filter_decls(const char* body, size_t n, char* out, size_t cap) {
    size_t o = 0;
    out[0] = 0;
    size_t i = 0;
    while (i < n) {
        size_t start = i;
        int depth = 0;
        char quote = 0;
        while (i < n) {
            char c = body[i];
            if (quote) { if (c == quote) quote = 0; }
            else if (c == '"' || c == '\'') quote = c;
            else if (c == '(') depth++;
            else if (c == ')' && depth) depth--;
            else if (c == ';' && !depth) break;
            i++;
        }
        char decl[256];
        size_t dl = i - start < sizeof(decl) - 1 ? i - start : sizeof(decl) - 1;
        memcpy(decl, body + start, dl);
        decl[dl] = 0;
        i++;
        char* colon = strchr(decl, ':');
        if (!colon) continue;
        *colon = 0;
        char* name = decl;
        char* value = colon + 1;
        while (isspace((unsigned char)*name)) name++;
        for (char* p = name + strlen(name); p > name && isspace((unsigned char)p[-1]);) *--p = 0;
        for (char* p = name; *p; p++) *p = (char)tolower((unsigned char)*p);
        char* imp = strstr(value, "!");
        if (imp) *imp = 0;
        while (isspace((unsigned char)*value)) value++;
        for (char* p = value + strlen(value); p > value && isspace((unsigned char)p[-1]);) *--p = 0;
        if (!*value || strstr(value, "var(") || strstr(value, "calc(")) continue;

        if (!strcmp(name, "display") || !strcmp(name, "position") || !strcmp(name, "font-weight") ||
            !strcmp(name, "font-style") || !strcmp(name, "text-align") || !strcmp(name, "text-transform") ||
            !strcmp(name, "list-style-type") || !strcmp(name, "background-color") || !strcmp(name, "background")) {
            decl_put(out, cap, &o, name, value);
        } else if (!strcmp(name, "list-style")) {
            decl_put(out, cap, &o, "list-style-type", strstr(value, "none") ? "none" : value);
        } else if (!strcmp(name, "text-decoration") || !strcmp(name, "text-decoration-line")) {
            const char* d = strstr(value, "underline") ? "underline"
                          : strstr(value, "line-through") ? "line-through" : "none";
            decl_put(out, cap, &o, "text-decoration", d);
        } else if (!strcmp(name, "visibility")) {
            if (!strcasecmp(value, "hidden") || !strcasecmp(value, "collapse"))
                decl_put(out, cap, &o, "display", "none");
        } else if (!strcmp(name, "font-size")) {
            int px = css_keyword_size(value);
            if (px || css_px(value, 16, &px)) decl_px(out, cap, &o, "font-size", px);
        } else if (!strcmp(name, "font")) {
            /* "italic bold 14px/1.4 serif": pick out the size, weight and style */
            char* save = NULL;
            for (char* t = strtok_r(value, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
                char* slash = strchr(t, '/');
                if (slash) *slash = 0;
                int px;
                if (!strcasecmp(t, "bold") || !strcmp(t, "700") || !strcmp(t, "800") || !strcmp(t, "900"))
                    decl_put(out, cap, &o, "font-weight", "bold");
                else if (!strcasecmp(t, "italic")) decl_put(out, cap, &o, "font-style", "italic");
                else if (isdigit((unsigned char)t[0]) && strpbrk(t, "pxemrt%") && css_px(t, 16, &px)) {
                    decl_px(out, cap, &o, "font-size", px);
                    break;
                }
            }
        } else if (!strcmp(name, "margin") || !strcmp(name, "padding")) {
            int v[4], k = 0;
            char* save = NULL;
            for (char* t = strtok_r(value, " ", &save); t && k < 4; t = strtok_r(NULL, " ", &save)) {
                if (!css_px(t, 0, &v[k])) v[k] = 0;
                k++;
            }
            if (k == 0) continue;
            if (k == 1) v[1] = v[2] = v[3] = v[0];
            else if (k == 2) { v[2] = v[0]; v[3] = v[1]; }
            else if (k == 3) v[3] = v[1];
            static const char* sides[] = {"-top", "-right", "-bottom", "-left"};
            for (int s = 0; s < 4; s++) {
                char nm[16];
                snprintf(nm, sizeof(nm), "%s%s", name[0] == 'm' ? "margin" : "padding", sides[s]);
                decl_px(out, cap, &o, nm, v[s] < 0 ? 0 : v[s]);
            }
        } else if (!strncmp(name, "margin-", 7) || !strncmp(name, "padding-", 8)) {
            int px;
            if (css_px(value, 0, &px)) decl_px(out, cap, &o, name, px < 0 ? 0 : px);
        } else if (!strcmp(name, "border") || !strcmp(name, "border-width")) {
            int px = 0;
            if (!strstr(value, "none") && !strstr(value, "hidden")) {
                char* save = NULL;
                for (char* t = strtok_r(value, " ", &save); t; t = strtok_r(NULL, " ", &save))
                    if (isdigit((unsigned char)t[0]) && css_px(t, 0, &px)) break;
                    else if (!strcasecmp(t, "thin") || !strcasecmp(t, "medium") || !strcasecmp(t, "thick")) { px = 1; break; }
            }
            decl_px(out, cap, &o, "border-width", px > 0 ? 1 : 0);
        }
    }
    return o;
}

/* One compound selector only: descendant/child/sibling combinators,
 * pseudo-classes and attribute selectors are dropped, because the cascade
 * matches only the last compound and would apply them too widely. */
static bool simple_selector(const char* s, size_t n) {
    if (n == 0 || n >= EB_CSS_MAX_SELECTOR) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!(isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '#' || c == '*'))
            return false;
    }
    return true;
}

static size_t rewrite_css(const char* s, size_t n, char* out, size_t cap) {
    size_t o = 0, i = 0;
    out[0] = 0;
    char decls[1024];
    while (i < n) {
        while (i < n && (isspace((unsigned char)s[i]) || s[i] == '}' || s[i] == ';')) i++;
        if (i >= n) break;
        size_t brace = i;
        while (brace < n && s[brace] != '{' && !(s[i] == '@' && s[brace] == ';')) brace++;
        if (brace >= n) break;
        if (s[brace] == ';') { i = brace + 1; continue; } /* @import, @charset */
        size_t close = brace + 1;
        for (int depth = 1; close < n; close++) {
            if (s[close] == '{') depth++;
            else if (s[close] == '}' && --depth == 0) break;
        }
        size_t next = close < n ? close + 1 : n;
        if (s[i] == '@') { i = next; continue; } /* @media, @font-face, @keyframes */
        size_t dl = filter_decls(s + brace + 1, close - brace - 1, decls, sizeof(decls));
        if (dl) {
            size_t p = i;
            while (p < brace) {
                size_t q = p;
                while (q < brace && s[q] != ',') q++;
                size_t a = p, b = q;
                while (a < b && isspace((unsigned char)s[a])) a++;
                while (b > a && isspace((unsigned char)s[b - 1])) b--;
                if (simple_selector(s + a, b - a) && o + (b - a) + dl + 3 < cap) {
                    memcpy(out + o, s + a, b - a);
                    o += b - a;
                    out[o++] = '{';
                    memcpy(out + o, decls, dl);
                    o += dl;
                    out[o++] = '}';
                    out[o] = 0;
                }
                p = q + 1;
            }
        }
        i = next;
    }
    return o;
}

static void load_styles(mos_web_site_t* site, const char* html, size_t len) {
    site->sheet = eb_platform_alloc(sizeof(eb_stylesheet_t));
    if (!site->sheet) return;
    eb_css_init_stylesheet(site->sheet);
    char* raw = eb_platform_alloc(SITE_CSS_MAX);
    char* css = eb_platform_alloc(SITE_CSS_MAX);
    if (raw && css) {
        size_t n = collect_styles(html, len, raw, SITE_CSS_MAX);
        n = rewrite_css(raw, n, css, SITE_CSS_MAX);
        if (n) eb_css_parse(site->sheet, css, n);
    }
    eb_platform_free(raw);
    eb_platform_free(css);
}

/* ----------------------------------------------------------------- text -- */

static int put_utf8(char* out, unsigned cp) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xc0 | cp >> 6); out[1] = (char)(0x80 | (cp & 0x3f)); return 2; }
    if (cp < 0x10000) {
        out[0] = (char)(0xe0 | cp >> 12); out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        out[2] = (char)(0x80 | (cp & 0x3f)); return 3;
    }
    if (cp < 0x110000) {
        out[0] = (char)(0xf0 | cp >> 18); out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3f)); out[3] = (char)(0x80 | (cp & 0x3f)); return 4;
    }
    return 0;
}

/* The bundled fonts are ASCII plus a bullet: typographic punctuation is
 * written as its ASCII look-alike so it does not render as a gap. */
static int put_cp(char* out, unsigned cp) {
    switch (cp) {
        case 0xa0: case 0x2002: case 0x2003: case 0x2009: case 0x202f: out[0] = ' '; return 1;
        case 0x200b: case 0x200c: case 0x200d: case 0xfeff: case 0xad: return 0;
        case 0x2018: case 0x2019: case 0x201a: case 0x2032: out[0] = '\''; return 1;
        case 0x201c: case 0x201d: case 0x201e: case 0x2033: case 0xab: case 0xbb: out[0] = '"'; return 1;
        case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: out[0] = '-'; return 1;
        case 0x2026: memcpy(out, "...", 3); return 3;
        case 0xb7: case 0x2027: return put_utf8(out, 0x2022);
        case 0xa9: memcpy(out, "(c)", 3); return 3;
        case 0xae: memcpy(out, "(R)", 3); return 3;
        case 0x2122: memcpy(out, "TM", 2); return 2;
        case 0x2190: memcpy(out, "<-", 2); return 2;
        case 0x2192: memcpy(out, "->", 2); return 2;
        default: return put_utf8(out, cp);
    }
}

static unsigned named_entity(const char* name, size_t n) {
    static const struct { const char* k; unsigned cp; } ents[] = {
        {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", 0xa0},
        {"mdash", 0x2014}, {"ndash", 0x2013}, {"hellip", 0x2026}, {"lsquo", 0x2018},
        {"rsquo", 0x2019}, {"ldquo", 0x201c}, {"rdquo", 0x201d}, {"laquo", 0xab}, {"raquo", 0xbb},
        {"copy", 0xa9}, {"reg", 0xae}, {"trade", 0x2122}, {"middot", 0xb7}, {"bull", 0x2022},
        {"deg", 0xb0}, {"times", 'x'}, {"larr", 0x2190}, {"rarr", 0x2192}, {"shy", 0xad},
        {"thinsp", 0x2009}, {"ensp", 0x2002}, {"emsp", 0x2003}, {"zwj", 0x200d}, {"zwnj", 0x200c},
        {NULL, 0}};
    for (int i = 0; ents[i].k; i++)
        if (strlen(ents[i].k) == n && strncmp(ents[i].k, name, n) == 0) return ents[i].cp;
    return 0;
}

/* Decode one entity at s ("&..."). Returns bytes consumed, 0 if none. */
static size_t entity(const char* s, size_t n, unsigned* cp) {
    size_t i = 1;
    if (i < n && s[i] == '#') {
        i++;
        int base = 10;
        if (i < n && (s[i] == 'x' || s[i] == 'X')) { base = 16; i++; }
        unsigned v = 0;
        size_t digits = 0;
        while (i < n && digits < 8 && (base == 16 ? isxdigit((unsigned char)s[i]) : isdigit((unsigned char)s[i]))) {
            v = v * (unsigned)base + (unsigned)(isdigit((unsigned char)s[i]) ? s[i] - '0' : (tolower((unsigned char)s[i]) - 'a' + 10));
            i++;
            digits++;
        }
        if (!digits) return 0;
        if (i < n && s[i] == ';') i++;
        *cp = v ? v : 0xfffd;
        return i;
    }
    size_t start = i;
    while (i < n && i - start < 8 && isalpha((unsigned char)s[i])) i++;
    if (i >= n || s[i] != ';') return 0;
    unsigned v = named_entity(s + start, i - start);
    if (!v) return 0;
    *cp = v;
    return i + 1;
}

static unsigned utf8_cp(const unsigned char* s, size_t n, size_t* len) {
    unsigned c = s[0];
    size_t l = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
    if (l > n) l = 1;
    for (size_t i = 1; i < l; i++) if ((s[i] & 0xc0) != 0x80) l = 1;
    *len = l;
    if (l == 1) return c < 0x80 ? c : 0; /* 0: invalid byte, dropped */
    unsigned cp = c & (0x3f >> (l - 1));
    for (size_t i = 1; i < l; i++) cp = cp << 6 | (s[i] & 0x3f);
    return cp;
}

/* Append normalized text to the pool. Outside pre, whitespace collapses to
 * one space, a leading one only when site->space or the text starts with
 * whitespace. Returns the length written. */
static uint32_t pool_text(mos_web_site_t* site, const char* t, size_t n, uint8_t flags, int transform) {
    uint32_t start = site->pool_len;
    char* out = site->pool;
    uint32_t o = start;
    bool pre = flags & F_PRE;
    bool ws = site->space;
    size_t i = 0;
    while (i < n) {
        if (o + 8 >= SITE_POOL_MAX) { site->truncated = true; break; }
        unsigned cp;
        size_t used;
        if (t[i] == '&' && (used = entity(t + i, n - i, &cp)) > 0) {
        } else {
            cp = utf8_cp((const unsigned char*)t + i, n - i, &used);
        }
        i += used;
        if (!cp) continue;
        if (!pre && (cp == ' ' || cp == '\n' || cp == '\t' || cp == '\r' || cp == '\f' || cp == 0xa0)) {
            ws = true;
            continue;
        }
        if (pre && cp == '\r') continue;
        if (pre && cp == '\t') { memcpy(out + o, "    ", 4); o += 4; continue; }
        if (ws && !pre) { out[o++] = ' '; ws = false; }
        if (cp < 0x80 && transform == EB_TEXT_TRANSFORM_UPPERCASE) cp = (unsigned)toupper((int)cp);
        else if (cp < 0x80 && transform == EB_TEXT_TRANSFORM_LOWERCASE) cp = (unsigned)tolower((int)cp);
        o += (uint32_t)put_cp(out + o, cp);
    }
    if (ws && !pre && o > start) out[o++] = ' ';
    site->space = ws && o == start;
    site->pool_len = o;
    return o - start;
}

/* ---------------------------------------------------------------- build -- */

static op_t* add_op(mos_web_site_t* site, uint8_t kind) {
    if (site->op_count >= SITE_OPS_MAX) { site->truncated = true; return NULL; }
    op_t* op = &site->ops[site->op_count++];
    memset(op, 0, sizeof(*op));
    op->kind = kind;
    op->link = -1;
    return op;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void op_box(op_t* op, const eb_computed_style_t* s) {
    op->font = (uint8_t)clampi(s->font_size, 6, 96);
    op->align = (uint8_t)s->text_align;
    op->mt = (int16_t)clampi(s->margin.top, 0, 40);
    op->mb = (int16_t)clampi(s->margin.bottom, 0, 40);
    op->ml = (int16_t)clampi(s->margin.left, 0, 48);
    op->mr = (int16_t)clampi(s->margin.right, 0, 48);
    op->pt = (int16_t)clampi(s->padding.top, 0, 32);
    op->pb = (int16_t)clampi(s->padding.bottom, 0, 32);
    op->pl = (int16_t)clampi(s->padding.left, 0, 32);
    op->pr = (int16_t)clampi(s->padding.right, 0, 32);
}

static void emit_text(mos_web_site_t* site, const frame_t* f, const char* t, size_t n) {
    uint32_t start = site->pool_len;
    uint32_t len = pool_text(site, t, n, f->flags, f->style.text_transform);
    if (!len) return;
    op_t* op = add_op(site, OP_TEXT);
    if (!op) { site->pool_len = start; return; }
    op->font = (uint8_t)clampi(f->style.font_size, 6, 96);
    op->flags = f->flags;
    op->link = f->link;
    op->text = start;
    op->len = len;
}

static int add_link(mos_web_site_t* site, const char* href) {
    if (!href || !site->resolve || site->link_count >= SITE_LINKS_MAX) return -1;
    link_t* l = &site->links[site->link_count];
    l->status = (uint8_t)site->resolve(site->resolve_ctx, site->base, href, site->url, sizeof(site->url));
    l->url = 0;
    if (l->status == MOS_WEB_SITE_LINK_OK) {
        size_t n = strnlen(site->url, sizeof(site->url) - 1);
        if (site->pool_len + n + 1 >= SITE_POOL_MAX) { site->truncated = true; return -1; }
        l->url = site->pool_len;
        memcpy(site->pool + site->pool_len, site->url, n);
        site->pool[site->pool_len + n] = 0;
        site->pool_len += (uint32_t)n + 1;
    }
    return (int)site->link_count++;
}

static bool tag_in(const char* tag, const char* const* list) {
    for (int i = 0; list[i]; i++) if (strcmp(tag, list[i]) == 0) return true;
    return false;
}

static const char* const k_skip[] = {"head", "script", "style", "noscript", "template", "svg",
    "iframe", "canvas", "object", "embed", "audio", "video", "map", "datalist", "math", "title",
    "meta", "link", "base", "source", "track", "param", "area", "dialog", "frame", "frameset", NULL};
static const char* const k_blocks[] = {"center", "dl", "dt", "dd", "caption", "legend", "menu", NULL};
static const char* const k_rowgroups[] = {"thead", "tbody", "tfoot", NULL};

static size_t text_chars(const eb_dom_node_t* n, int depth) {
    if (n->type == EB_NODE_TEXT) return strlen(n->text);
    if (n->type != EB_NODE_ELEMENT || depth > 24) return 0;
    size_t sum = 0;
    for (int i = 0; i < n->child_count && sum < 255; i++)
        if (n->children[i]) sum += text_chars(n->children[i], depth + 1);
    return sum;
}

static int colspan(const eb_dom_node_t* cell) {
    const char* v = eb_dom_get_attribute(cell, "colspan");
    return clampi(v ? atoi(v) : 1, 1, SITE_COLS_MAX);
}

/* Column count and per-column text weight, for a columned layout. */
static void table_shape(const eb_dom_node_t* table, op_t* op) {
    int cols = 0;
    unsigned weight[SITE_COLS_MAX] = {0};
    for (int i = 0; i < table->child_count; i++) {
        const eb_dom_node_t* g = table->children[i];
        if (!g || g->type != EB_NODE_ELEMENT) continue;
        int rows = tag_in(g->tag, k_rowgroups) ? g->child_count : 1;
        for (int r = 0; r < rows; r++) {
            const eb_dom_node_t* tr = tag_in(g->tag, k_rowgroups) ? g->children[r] : g;
            if (!tr || tr->type != EB_NODE_ELEMENT || strcmp(tr->tag, "tr")) continue;
            int col = 0;
            for (int c = 0; c < tr->child_count; c++) {
                const eb_dom_node_t* td = tr->children[c];
                if (!td || td->type != EB_NODE_ELEMENT || (strcmp(td->tag, "td") && strcmp(td->tag, "th"))) continue;
                int span = colspan(td);
                if (col + span > SITE_COLS_MAX) { op->cols = 0; return; }
                if (span == 1) {
                    unsigned w = (unsigned)text_chars(td, 0);
                    if (w > weight[col]) weight[col] = w;
                }
                col += span;
            }
            if (col > cols) cols = col;
        }
    }
    op->cols = (uint8_t)cols;
    for (int c = 0; c < cols; c++) op->weight[c] = (uint8_t)clampi((int)weight[c], 4, 255);
}

static int luma(eb_color_t c) { return (c.r * 299 + c.g * 587 + c.b * 114) / 1000; }

static const frame_t* nearest_opened(const mos_web_site_t* site, int depth) {
    for (int k = depth - 1; k >= 0; k--)
        if (site->frames[k].opened != OP_NONE) return &site->frames[k];
    return NULL;
}

static void emit_control(mos_web_site_t* site, frame_t* c, const char* text) {
    uint8_t saved = c->flags;
    c->flags = (uint8_t)((c->flags & ~F_PRE) | F_BOXED);
    site->space = true;
    emit_text(site, c, text, strlen(text));
    site->space = true;
    c->flags = saved;
}

static const eb_dom_node_t* first_child_tag(const eb_dom_node_t* n, const char* tag, int depth) {
    for (int i = 0; i < n->child_count; i++) {
        const eb_dom_node_t* c = n->children[i];
        if (!c || c->type != EB_NODE_ELEMENT) continue;
        if (strcmp(c->tag, tag) == 0) return c;
        if (depth < 4) {
            const eb_dom_node_t* f = first_child_tag(c, tag, depth + 1);
            if (f) return f;
        }
    }
    return NULL;
}

/* Starts element n under frames[depth-1]. Returns true when its children
 * should be walked (frame written to frames[depth]). */
static bool enter_element(mos_web_site_t* site, int depth, const eb_dom_node_t* n) {
    const frame_t* p = &site->frames[depth - 1];
    const char* tag = n->tag;
    if (!tag[0] || tag_in(tag, k_skip) || eb_dom_has_attribute(n, "hidden")) return false;
    const char* aria = eb_dom_get_attribute(n, "aria-hidden");
    if (aria && strcmp(aria, "true") == 0) return false;

    frame_t* c = &site->frames[depth];
    memset(c, 0, sizeof(*c));
    c->node = n;
    c->link = p->link;
    c->flags = p->flags & F_INHERITED;
    c->opened = OP_NONE;
    c->style = eb_css_resolve_style_inherited(site->sheet, tag, eb_dom_get_attribute(n, "id"),
                                              eb_dom_get_attribute(n, "class"), &p->style);
    const char* inline_css = eb_dom_get_attribute(n, "style");
    if (inline_css) {
        char decls[512];
        if (filter_decls(inline_css, strlen(inline_css), decls, sizeof(decls)))
            eb_css_apply_inline_style(&c->style, decls);
    }
    bool root = !strcmp(tag, "html") || !strcmp(tag, "body");
    if (root) c->style.display = EB_DISPLAY_BLOCK; /* pages hide these until scripts run */
    if (c->style.display == EB_DISPLAY_NONE || c->style.position == EB_POSITION_FIXED) return false;
    if (c->style.font_size < 6 || c->style.font_size > 96) c->style.font_size = p->style.font_size;

    if (!strcmp(tag, "a")) {
        const char* href = eb_dom_get_attribute(n, "href");
        if (href && href[0]) {
            int link = add_link(site, href);
            if (link >= 0) c->link = (int16_t)link;
        }
    }
    /* Links stay underlined whatever the CSS says: on e-ink it is the only cue. */
    if (c->style.text_decoration == EB_TEXT_DECORATION_UNDERLINE || c->link >= 0) c->flags |= F_UNDERLINE;
    else if (c->style.text_decoration == EB_TEXT_DECORATION_LINE_THROUGH) c->flags |= F_STRIKE;
    bool paint = false;
    if (c->style.background_color.a > 0) {
        bool dark = luma(c->style.background_color) < 100;
        paint = dark != !!(p->flags & F_INVERT);
        c->flags = (uint8_t)(dark ? c->flags | F_INVERT : c->flags & ~F_INVERT);
    }
    if (!strcmp(tag, "pre") || !strcmp(tag, "textarea") || !strcmp(tag, "listing") || !strcmp(tag, "xmp"))
        c->flags |= F_PRE;

    if (!strcmp(tag, "br")) { add_op(site, OP_BREAK); site->space = false; return false; }
    if (!strcmp(tag, "hr")) {
        op_t* op = add_op(site, OP_RULE);
        if (op) op_box(op, &c->style);
        return false;
    }
    if (!strcmp(tag, "img")) {
        const char* alt = eb_dom_get_attribute(n, "alt");
        if (alt && alt[0]) {
            char buf[EB_DOM_MAX_ATTR_LEN + 2];
            snprintf(buf, sizeof(buf), "[%s]", alt);
            emit_text(site, c, buf, strlen(buf));
        }
        return false;
    }
    if (!strcmp(tag, "input")) {
        const char* type = eb_dom_get_attribute(n, "type");
        const char* value = eb_dom_get_attribute(n, "value");
        const char* ph = eb_dom_get_attribute(n, "placeholder");
        type = type ? type : "text";
        if (!strcasecmp(type, "hidden")) return false;
        if (!strcasecmp(type, "checkbox")) emit_control(site, c, "[ ]");
        else if (!strcasecmp(type, "radio")) emit_control(site, c, "( )");
        else if (!strcasecmp(type, "submit") || !strcasecmp(type, "button") || !strcasecmp(type, "reset"))
            emit_control(site, c, value && value[0] ? value : "Submit");
        else if (!strcasecmp(type, "image")) emit_control(site, c, "Submit");
        else emit_control(site, c, value && value[0] ? value : ph && ph[0] ? ph : "          ");
        return false;
    }
    if (!strcmp(tag, "select")) {
        const eb_dom_node_t* opt = first_child_tag(n, "option", 0);
        char buf[128] = "";
        if (opt) eb_dom_get_inner_text(opt, buf, sizeof(buf) - 4);
        strcat(buf, " v");
        emit_control(site, c, buf);
        return false;
    }
    if (!strcmp(tag, "button") || !strcmp(tag, "textarea")) c->flags |= F_BOXED;

    if (!strcmp(tag, "ul") || !strcmp(tag, "ol") || !strcmp(tag, "menu")) {
        c->list = (uint8_t)(c->style.list_style ? c->style.list_style : EB_LIST_STYLE_NONE);
        if (!strcmp(tag, "ol")) {
            const char* st = eb_dom_get_attribute(n, "start");
            c->counter = st ? atoi(st) : 1;
            if (c->list == EB_LIST_STYLE_DISC) c->list = EB_LIST_STYLE_DECIMAL;
        }
        if (!c->list) c->list = 0xff; /* a list, without markers */
    }

    const frame_t* structural = nearest_opened(site, depth);
    uint8_t kind = OP_NONE;
    if (tag_in(tag, k_rowgroups)) kind = OP_NONE;
    else if (!strcmp(tag, "table") && c->style.display == EB_DISPLAY_TABLE) kind = OP_TABLE;
    else if (!strcmp(tag, "tr") && structural && structural->opened == OP_TABLE) kind = OP_ROW;
    else if ((!strcmp(tag, "td") || !strcmp(tag, "th")) && structural && structural->opened == OP_ROW) kind = OP_CELL;
    else if (root || (c->style.display != EB_DISPLAY_INLINE && c->style.display != EB_DISPLAY_INLINE_BLOCK))
        kind = OP_BLOCK;
    else if (tag_in(tag, k_blocks)) kind = OP_BLOCK;
    if (!strcmp(tag, "center")) c->style.text_align = EB_TEXT_ALIGN_CENTER;
    /* As in browsers' quirks mode, tables do not inherit text-align
     * (<center><table> centres the table, not every cell). */
    if (kind == OP_TABLE)
        c->style.text_align = eb_css_resolve_style(site->sheet, tag, eb_dom_get_attribute(n, "id"),
                                                   eb_dom_get_attribute(n, "class")).text_align;
    if (!strcmp(tag, "dd")) c->style.margin.left = 40;

    if (kind != OP_NONE) {
        op_t* op = add_op(site, kind);
        if (!op) return false;
        op_box(op, &c->style);
        if (paint) op->flags |= F_FILL | (c->flags & F_INVERT);
        if (c->style.border_width > 0) op->flags |= F_FRAME;
        if (kind == OP_TABLE) table_shape(n, op);
        if (kind == OP_CELL) {
            frame_t* row = (frame_t*)structural;
            op->col = (uint8_t)clampi(row->counter, 0, SITE_COLS_MAX - 1);
            op->span = (uint8_t)colspan(n);
            row->counter += op->span;
        }
        c->opened = kind;
        site->space = false;
        if (!strcmp(tag, "li") && c->style.list_style != EB_LIST_STYLE_NONE) {
            for (int k = depth - 1; k >= 0; k--) {
                frame_t* list = &site->frames[k];
                if (!list->list) continue;
                if (list->list == EB_LIST_STYLE_DECIMAL) {
                    char num[16];
                    snprintf(num, sizeof(num), "%d. ", list->counter++);
                    emit_text(site, c, num, strlen(num));
                } else if (list->list != 0xff && list->list != EB_LIST_STYLE_NONE) {
                    emit_text(site, c, "\xe2\x80\xa2 ", 4);
                }
                site->space = false;
                break;
            }
        }
    }
    return true;
}

static void walk(mos_web_site_t* site, const eb_dom_node_t* doc) {
    frame_t* f = &site->frames[0];
    memset(f, 0, sizeof(*f));
    f->node = doc;
    f->style = eb_css_default_style(NULL);
    f->link = -1;
    f->opened = OP_NONE;
    int depth = 1;
    while (depth > 0) {
        f = &site->frames[depth - 1];
        if (f->next >= f->node->child_count) {
            if (f->opened != OP_NONE) add_op(site, OP_END);
            if (f->opened != OP_NONE) site->space = false;
            depth--;
            continue;
        }
        const eb_dom_node_t* n = f->node->children[f->next++];
        if (!n) continue;
        if (site->op_count >= SITE_OPS_MAX - 2 * SITE_DEPTH_MAX) {
            /* leave room to close every open block */
            site->truncated = true;
            f->next = f->node->child_count;
            continue;
        }
        if (n->space_before) site->space = true;
        if (n->type == EB_NODE_TEXT) {
            emit_text(site, f, n->text, strlen(n->text));
            continue;
        }
        if (n->type != EB_NODE_ELEMENT) continue;
        if (depth >= SITE_DEPTH_MAX) { site->truncated = true; continue; }
        if (enter_element(site, depth, n)) depth++;
    }
}

bool mos_web_site_build(mos_web_site_t* site, const char* html, size_t len, const char* base_url,
                        mos_web_site_resolve_fn resolve, void* resolve_ctx) {
    if (!site) return false;
    site->op_count = site->pool_len = site->link_count = site->item_count = 0;
    site->page_count = 0;
    site->title[0] = 0;
    site->truncated = false;
    site->space = false;
    site->base = base_url ? base_url : "";
    site->resolve = resolve;
    site->resolve_ctx = resolve_ctx;
    if (!html || !len) return true;

    load_styles(site, html, len);
    eb_dom_set_node_limit(SITE_NODES_MAX);
    eb_dom_node_t* doc = eb_html_parse(html, len);
    if (eb_dom_limit_hit()) site->truncated = true;
    eb_dom_set_node_limit(0);
    if (doc) {
        const eb_dom_node_t* title = eb_dom_find_by_tag(doc, "title");
        if (title) {
            char buf[256];
            eb_dom_get_inner_text(title, buf, sizeof(buf));
            uint32_t start = site->pool_len;
            site->space = false;
            uint32_t n = pool_text(site, buf, strlen(buf), 0, 0);
            snprintf(site->title, sizeof(site->title), "%.*s", (int)n, site->pool + start);
            site->pool_len = start;
            site->space = false;
        }
        walk(site, doc);
        eb_dom_destroy(doc);
    }
    eb_platform_free(site->sheet);
    site->sheet = NULL;
    site->base = NULL;
    return doc != NULL;
}

/* --------------------------------------------------------------- layout -- */

static int add_item(mos_web_site_t* site, uint8_t kind, int font, uint8_t flags, int x, int32_t y,
                    int w, int32_t h, uint32_t text, uint32_t len, int link) {
    if (site->item_count >= SITE_ITEMS_MAX) { site->truncated = true; return -1; }
    mos_web_site_item_t* it = &site->items[site->item_count];
    it->kind = kind;
    it->font = (uint8_t)font;
    it->flags = flags;
    it->x = (int16_t)x;
    it->y = y;
    it->w = (int16_t)(w < 0 ? 0 : w);
    it->h = h;
    it->text = text;
    it->len = (uint16_t)(len > 0xffff ? 0xffff : len);
    it->link = (int16_t)link;
    return (int)site->item_count++;
}

static int font_index(const mos_web_site_t* site, int css_px) {
    /* 16 CSS px is the body size, drawn in the 28 px Reader font */
    int target = css_px * 7 / 4;
    int best = 0;
    for (int i = 0; i < site->font_count; i++)
        if (site->fonts[i].px <= target) best = i;
    return best;
}

static int measure(mos_web_site_t* site, int font, uint32_t text, uint32_t len) {
    return site->measure(site->measure_ctx, font, site->pool + text, len);
}

static lctx_t* top_ctx(mos_web_site_t* site) { return &site->ctx[site->depth - 1]; }

static void flush_line(mos_web_site_t* site) {
    site->line_space = false;
    if (!site->nfrag) return;
    lctx_t* c = top_ctx(site);
    int lh = 0, asc = 0;
    for (int i = 0; i < site->nfrag; i++) {
        const mos_web_site_font_t* f = &site->fonts[site->frags[i].font];
        if (f->line_height > lh) lh = f->line_height;
        if (f->line_height - f->base_line > asc) asc = f->line_height - f->base_line;
    }
    int free_w = c->w - site->line_w;
    int off = free_w <= 0 ? 0 : c->align == EB_TEXT_ALIGN_CENTER ? free_w / 2
            : c->align == EB_TEXT_ALIGN_RIGHT ? free_w : 0;
    for (int i = 0; i < site->nfrag; i++) {
        const frag_t* fr = &site->frags[i];
        const mos_web_site_font_t* f = &site->fonts[fr->font];
        int x = c->x + off + fr->x;
        int32_t y = site->y + asc - (f->line_height - f->base_line);
        bool invert = fr->flags & F_INVERT;
        if (invert != c->dark)
            add_item(site, MOS_WEB_SITE_FILL, 0, invert ? 0 : MOS_WEB_SITE_INVERT, x - 3, site->y,
                     fr->w + 6, lh, 0, 0, -1);
        if (fr->flags & F_BOXED)
            add_item(site, MOS_WEB_SITE_FRAME, 0, 0, x - BOX_PAD + 1, site->y + 1, fr->w + 2 * BOX_PAD - 2,
                     lh - 2, 0, 0, -1);
        uint8_t flags = (uint8_t)((fr->flags & F_UNDERLINE ? MOS_WEB_SITE_UNDERLINE : 0) |
                                  (fr->flags & F_STRIKE ? MOS_WEB_SITE_STRIKE : 0) |
                                  (invert ? MOS_WEB_SITE_INVERT : 0));
        add_item(site, MOS_WEB_SITE_TEXT, fr->font, flags, x, y, fr->w, f->line_height, fr->text,
                 fr->len, fr->link);
    }
    site->y += lh + LINE_GAP;
    site->nfrag = 0;
    site->line_w = 0;
}

static void place_frag(mos_web_site_t* site, uint32_t op_index, const op_t* op, int font,
                       uint32_t text, uint32_t len, int w, int gap) {
    const int pad = op->flags & F_BOXED ? BOX_PAD : 0;
    if (site->nfrag) {
        frag_t* last = &site->frags[site->nfrag - 1];
        if (gap && last->op == op_index && last->text + last->len + 1 == text) {
            last->len = text + len - last->text;
            last->w += gap + w;
            site->line_w += gap + w;
            return;
        }
    }
    if (site->nfrag >= LINE_FRAGS_MAX) { flush_line(site); gap = 0; }
    frag_t* fr = &site->frags[site->nfrag++];
    fr->font = (uint8_t)font;
    fr->flags = op->flags;
    fr->link = op->link;
    fr->op = op_index;
    fr->text = text;
    fr->len = len;
    fr->x = site->line_w + gap + pad;
    fr->w = w;
    site->line_w += gap + w + 2 * pad;
}

/* Longest prefix of [text, text+len) that fits avail, at least one code point. */
static uint32_t fit_prefix(mos_web_site_t* site, int font, uint32_t text, uint32_t len, int avail, int* w) {
    const char* s = site->pool + text;
    uint32_t lo = 1;
    while (lo < len && ((unsigned char)s[lo] & 0xc0) == 0x80) lo++;
    uint32_t hi = len;
    *w = measure(site, font, text, lo);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo + 1) / 2;
        while (mid < len && ((unsigned char)s[mid] & 0xc0) == 0x80) mid++;
        if (mid > hi) mid = hi;
        if (mid <= lo) break;
        int mw = measure(site, font, text, mid);
        if (mw <= avail) { lo = mid; *w = mw; }
        else {
            hi = mid - 1;
            while (hi > lo && ((unsigned char)s[hi] & 0xc0) == 0x80) hi--;
        }
    }
    return lo;
}

static void place_word(mos_web_site_t* site, uint32_t op_index, const op_t* op, int font,
                       uint32_t text, uint32_t len) {
    lctx_t* c = top_ctx(site);
    int gap = site->line_space && site->nfrag ? site->space_w[font] : 0;
    site->line_space = false;
    int w = measure(site, font, text, len);
    const int pad = op->flags & F_BOXED ? 2 * BOX_PAD : 0;
    if (site->nfrag && site->line_w + gap + w + pad > c->w) { flush_line(site); gap = 0; }
    while (w > c->w - site->line_w - gap && len) {
        /* a word wider than the line: break it at code points */
        int pw;
        uint32_t n = fit_prefix(site, font, text, len, c->w - site->line_w - gap, &pw);
        place_frag(site, op_index, op, font, text, n, pw, gap);
        flush_line(site);
        gap = 0;
        text += n;
        len -= n;
        w = len ? measure(site, font, text, len) : 0;
    }
    if (len) place_frag(site, op_index, op, font, text, len, w, gap);
}

static void layout_text(mos_web_site_t* site, uint32_t op_index, const op_t* op) {
    int font = font_index(site, op->font);
    const char* t = site->pool + op->text;
    uint32_t i = 0, n = op->len;
    if (op->flags & F_PRE) {
        while (i <= n) {
            uint32_t j = i;
            while (j < n && t[j] != '\n') j++;
            if (j > i) {
                site->line_space = false;
                place_word(site, op_index, op, font, op->text + i, j - i);
            }
            if (j >= n) break;
            if (!site->nfrag) site->y += site->fonts[font].line_height + LINE_GAP;
            flush_line(site);
            i = j + 1;
        }
        return;
    }
    while (i < n) {
        if (t[i] == ' ') { site->line_space = true; i++; continue; }
        uint32_t j = i;
        while (j < n && t[j] != ' ') j++;
        place_word(site, op_index, op, font, op->text + i, j - i);
        i = j;
    }
}

static void open_margin(mos_web_site_t* site, int mt) {
    flush_line(site);
    if (mt > site->pending) site->pending = mt;
    site->y += site->pending;
    site->pending = 0;
}

static lctx_t* push_ctx(mos_web_site_t* site, uint8_t kind) {
    lctx_t* p = top_ctx(site);
    if (site->depth >= LAYOUT_DEPTH_MAX) return NULL;
    lctx_t* c = &site->ctx[site->depth++];
    *c = *p;
    c->kind = kind;
    c->fill = c->frame = -1;
    c->top = site->y;
    c->pb = c->mb = 0;
    c->columns = false;
    return c;
}

static void open_block(mos_web_site_t* site, const op_t* op, uint8_t kind, int x, int w) {
    lctx_t* c = push_ctx(site, kind);
    if (!c) { site->overflow++; return; }
    int nx = x + op->ml + op->pl, nw = w - op->ml - op->mr - op->pl - op->pr;
    if (op->flags & F_FRAME) { nx += 3; nw -= 6; }
    /* deep indents on a narrow panel: keep text readable */
    if (nw < 300 && nw < w / 2) { nx = x; nw = w; }
    c->x = nx;
    c->w = nw;
    c->align = op->align;
    if (op->flags & F_FILL) {
        c->dark = op->flags & F_INVERT;
        c->fill = add_item(site, MOS_WEB_SITE_FILL, 0, c->dark ? 0 : MOS_WEB_SITE_INVERT, x + op->ml,
                           site->y, w - op->ml - op->mr, 0, 0, 0, -1);
    }
    if (op->flags & F_FRAME)
        c->frame = add_item(site, MOS_WEB_SITE_FRAME, 0, 0, x + op->ml, site->y, w - op->ml - op->mr, 0, 0, 0, -1);
    site->y += op->pt + (op->flags & F_FRAME ? 3 : 0);
    c->pb = (int16_t)(op->pb + (op->flags & F_FRAME ? 3 : 0));
    c->mb = op->mb;
}

static void close_box(mos_web_site_t* site, const lctx_t* c) {
    site->y += c->pb;
    if (c->fill >= 0) site->items[c->fill].h = site->y - site->items[c->fill].y;
    if (c->frame >= 0) site->items[c->frame].h = site->y - site->items[c->frame].y;
}

static void layout_table(mos_web_site_t* site, const op_t* op) {
    open_margin(site, op->mt);
    lctx_t* p = top_ctx(site);
    int depth = site->depth;
    open_block(site, op, OP_TABLE, p->x, p->w);
    if (site->depth == depth) return;
    lctx_t* c = top_ctx(site);
    int cols = op->cols;
    int avail = c->w - COL_GAP * (cols - 1);
    if (cols < 2 || avail < COL_MIN * cols) return; /* stacked: rows and cells as blocks */
    unsigned total = 0;
    for (int i = 0; i < cols; i++) total += op->weight[i];
    int extra = avail - COL_MIN * cols, x = c->x;
    for (int i = 0; i < cols; i++) {
        c->colw[i] = COL_MIN + (int)((unsigned)extra * op->weight[i] / (total ? total : 1));
        c->colx[i] = x;
        x += c->colw[i] + COL_GAP;
    }
    c->cols = cols;
    c->columns = true;
}

static void layout_op(mos_web_site_t* site, uint32_t index) {
    const op_t* op = &site->ops[index];
    lctx_t* c = top_ctx(site);
    switch (op->kind) {
        case OP_TEXT:
            layout_text(site, index, op);
            break;
        case OP_BREAK:
            if (!site->nfrag) site->y += site->fonts[font_index(site, op->font)].line_height + LINE_GAP;
            flush_line(site);
            break;
        case OP_RULE:
            open_margin(site, op->mt);
            add_item(site, MOS_WEB_SITE_RULE, 0, c->dark ? MOS_WEB_SITE_INVERT : 0, c->x, site->y, c->w, 2, 0, 0, -1);
            site->y += 2;
            site->pending = op->mb;
            break;
        case OP_BLOCK:
            open_margin(site, op->mt);
            open_block(site, op, OP_BLOCK, c->x, c->w);
            break;
        case OP_TABLE:
            layout_table(site, op);
            break;
        case OP_ROW:
            if (!c->columns) {
                open_margin(site, op->mt);
                open_block(site, op, OP_BLOCK, c->x, c->w);
                break;
            }
            open_margin(site, 0);
            {
                lctx_t* r = push_ctx(site, OP_ROW);
                if (!r) { site->overflow++; break; }
                r->columns = true;
                r->row_top = r->row_bottom = site->y;
            }
            break;
        case OP_CELL:
            if (c->kind != OP_ROW || !c->columns) {
                open_margin(site, op->mt);
                open_block(site, op, OP_BLOCK, c->x, c->w);
                break;
            }
            {
                flush_line(site);
                int col = op->col < c->cols ? op->col : c->cols - 1;
                int last = col + op->span - 1 < c->cols ? col + op->span - 1 : c->cols - 1;
                int x = c->colx[col], w = c->colx[last] + c->colw[last] - x;
                site->y = c->row_top;
                op_t box = *op;
                box.ml = box.mr = 0;
                open_block(site, &box, OP_CELL, x, w);
            }
            break;
        case OP_END: {
            flush_line(site);
            if (site->overflow) { site->overflow--; break; }
            if (site->depth <= 1) break;
            lctx_t done = *c;
            site->depth--;
            lctx_t* parent = top_ctx(site);
            if (done.kind == OP_CELL) {
                close_box(site, &done);
                if (site->y > parent->row_bottom) parent->row_bottom = site->y;
                site->y = parent->row_top;
                site->pending = 0;
            } else if (done.kind == OP_ROW) {
                site->y = done.row_bottom + LINE_GAP;
                site->pending = 0;
            } else {
                close_box(site, &done);
                if (done.mb > site->pending) site->pending = done.mb;
            }
            break;
        }
    }
}

static void paginate(mos_web_site_t* site, int page_height) {
    int32_t end = site->y;
    for (uint32_t i = 0; i < site->item_count; i++) {
        const mos_web_site_item_t* it = &site->items[i];
        if (it->y + it->h > end) end = it->y + it->h;
    }
    int p = 0;
    site->page_top[0] = 0;
    while (p < SITE_PAGES_MAX) {
        int32_t top = site->page_top[p], bottom = top + page_height, next = bottom;
        for (uint32_t i = 0; i < site->item_count; i++) {
            const mos_web_site_item_t* it = &site->items[i];
            if (it->kind != MOS_WEB_SITE_TEXT && it->kind != MOS_WEB_SITE_RULE) continue;
            if (it->y > top && it->y < next && it->y + it->h > bottom) next = it->y;
        }
        site->page_top[++p] = next;
        if (next >= end) break;
    }
    if (p >= SITE_PAGES_MAX && site->page_top[p] < end) site->truncated = true;
    site->page_count = p;
}

void mos_web_site_layout(mos_web_site_t* site, int width, int page_height,
                         const mos_web_site_font_t* fonts, int font_count,
                         mos_web_site_measure_fn measure_fn, void* measure_ctx) {
    if (!site || !fonts || font_count <= 0 || !measure_fn) return;
    site->fonts = fonts;
    site->font_count = font_count > 16 ? 16 : font_count;
    site->measure = measure_fn;
    site->measure_ctx = measure_ctx;
    for (int i = 0; i < site->font_count; i++) site->space_w[i] = measure_fn(measure_ctx, i, " ", 1);
    site->item_count = 0;
    site->nfrag = site->line_w = 0;
    site->line_space = false;
    site->y = site->pending = 0;
    site->depth = 1;
    site->overflow = 0;
    lctx_t* root = &site->ctx[0];
    memset(root, 0, sizeof(*root));
    root->x = 0;
    root->w = width;
    root->fill = root->frame = -1;
    for (uint32_t i = 0; i < site->op_count; i++) layout_op(site, i);
    flush_line(site);
    site->y += site->pending;
    paginate(site, page_height);
}

int mos_web_site_item_count(const mos_web_site_t* site) { return site ? (int)site->item_count : 0; }

const mos_web_site_item_t* mos_web_site_item(const mos_web_site_t* site, int index) {
    if (!site || index < 0 || (uint32_t)index >= site->item_count) return NULL;
    return &site->items[index];
}

const char* mos_web_site_text(const mos_web_site_t* site, const mos_web_site_item_t* item) {
    return site && item ? site->pool + item->text : "";
}

int mos_web_site_link_status(const mos_web_site_t* site, int link) {
    if (!site || link < 0 || (uint32_t)link >= site->link_count) return MOS_WEB_SITE_LINK_INVALID;
    return site->links[link].status;
}

const char* mos_web_site_link_url(const mos_web_site_t* site, int link) {
    if (mos_web_site_link_status(site, link) != MOS_WEB_SITE_LINK_OK) return NULL;
    return site->pool + site->links[link].url;
}

int mos_web_site_page_count(const mos_web_site_t* site) { return site ? site->page_count : 0; }

int32_t mos_web_site_page_top(const mos_web_site_t* site, int page) {
    if (!site || page < 0 || page > site->page_count) return 0;
    return site->page_top[page];
}

int32_t mos_web_site_page_bottom(const mos_web_site_t* site, int page) {
    return mos_web_site_page_top(site, page + 1);
}

const char* mos_web_site_title(const mos_web_site_t* site) { return site ? site->title : ""; }

bool mos_web_site_truncated(const mos_web_site_t* site) { return site && site->truncated; }
