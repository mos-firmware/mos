#include "shell_internal.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#if defined(ESP_PLATFORM)
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#endif
#include "mos_net.h"
#include "mos_services.h"
#include "mos_web.h"
#include "mos_web_site.h"

#define WEB_TEXT_CAP (64 * 1024)
#define WEB_BLOCK_CAP 256
#define WEB_LINK_CAP 64
#define WEB_SPAN_CAP 512
#define WEB_BODY_WIDTH (684 - 2 * MOS_MARGIN)
#define WEB_BODY_HEIGHT 700

static lv_obj_t* s_page = NULL;
static mos_net_fetch_cancel_t s_cancel;
static atomic_bool s_completed = ATOMIC_VAR_INIT(false);
static mos_net_err_t s_load_err = MOS_NET_OK;
static char s_pending_url[512];
static char s_worker_url[512]; /* immutable until completion, including queued cancellation */
static bool s_busy = false;
/* UI-owned state. A cancelled worker still owns the model until it
 * publishes completion. A reopened Web may queue one new address. */
static bool s_discard;
static char s_queued_url[512];
static int s_target = -1; /* -1 pushes a new visit, otherwise restore this entry */
static void web_navigate(const char* url, int target);

typedef struct {
    uint32_t block, offset, span;
} web_cursor_t;

/* Keep Web's large document and persistence buffers out of internal SRAM.
 * During cancellation the worker retains the document until completion. */
typedef struct {
    mos_web_session_stack_t stack;
    mos_web_history_t history;
    mos_web_bookmarks_t bookmarks;
    char serialized[1 << 16];
    char text[WEB_TEXT_CAP];
    mos_web_html_block_t blocks[WEB_BLOCK_CAP];
    mos_web_html_link_t links[WEB_LINK_CAP];
    mos_web_html_span_t spans[WEB_SPAN_CAP];
    mos_web_page_t model;
    web_cursor_t starts[WEB_BLOCK_CAP];
    /* Site view: the page laid out from its own HTML/CSS. The worker builds
     * it next to the text model; the UI lays it out on completion. */
    mos_web_site_t* site;
    bool site_ok;
} web_storage_t;
static web_storage_t* s_web;
static bool s_site_view = true; /* Site view first; Reader is the fallback */
static int s_reader_pages = 1;

static void web_release(void) {
    mos_net_fetch_clear_cookies();
    if (!s_page) {
        if (s_web) mos_web_site_destroy(s_web->site);
        free(s_web);
        s_web = NULL;
    }
}

static void web_store_dir(void) { mkdir("/sdcard/metalio/e-ink/web", 0777); }

static void web_load_history(void) {
    web_store_dir();
    FILE* f = fopen("/sdcard/metalio/e-ink/web/history.bin", "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 1 << 20) { fclose(f); return; }
    void* buf = malloc((size_t)sz);
    if (!buf) { fclose(f); return; }
    if (fread(buf, 1, (size_t)sz, f) == (size_t)sz) {
        mos_web_history_deserialize(&s_web->history, buf, (size_t)sz);
    }
    free(buf);
    fclose(f);
}
static void web_save_history(void) {
    web_store_dir();
    size_t n = mos_web_history_serialize(&s_web->history, s_web->serialized, sizeof(s_web->serialized));
    if (n == 0) return;
    FILE* f = fopen("/sdcard/metalio/e-ink/web/history.bin", "wb");
    if (!f) return;
    fwrite(s_web->serialized, 1, n, f);
    fclose(f);
}
static void web_load_bookmarks(void) {
    web_store_dir();
    FILE* f = fopen("/sdcard/metalio/e-ink/web/bookmarks.bin", "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 1 << 20) { fclose(f); return; }
    void* buf = malloc((size_t)sz);
    if (!buf) { fclose(f); return; }
    if (fread(buf, 1, (size_t)sz, f) == (size_t)sz) {
        mos_web_bookmarks_deserialize(&s_web->bookmarks, buf, (size_t)sz);
    }
    free(buf);
    fclose(f);
}
static void web_save_bookmarks(void) {
    web_store_dir();
    size_t n = mos_web_bookmarks_serialize(&s_web->bookmarks, s_web->serialized, sizeof(s_web->serialized));
    if (n == 0) return;
    FILE* f = fopen("/sdcard/metalio/e-ink/web/bookmarks.bin", "wb");
    if (!f) return;
    fwrite(s_web->serialized, 1, n, f);
    fclose(f);
}

static void kb_ready_cb(lv_event_t* e);
static void go_cb(lv_event_t* e);
static void back_nav_cb(lv_event_t* e);
static void fwd_nav_cb(lv_event_t* e);
static void reload_cb(lv_event_t* e);
static void bookmark_cb(lv_event_t* e);
static void seg_click_cb(lv_event_t* e);
static void seg_denied_cb(lv_event_t* e);
static void retry_cb(lv_event_t* e);
static void prev_cb(lv_event_t* e);
static void next_cb(lv_event_t* e);
static void links_btn_cb(lv_event_t* e);
static void view_cb(lv_event_t* e);
static void address_btn_cb(lv_event_t* e);
static void web_show_address(void);

/* ---- search engines and home page (settings web.search, web.search_custom,
 * web.home) ---- */
typedef struct {
    const char* id;
    const char* name;
    const char* url; /* %s is replaced by the encoded words */
} web_engine_t;

/* Text-only pages read best here: DuckDuckGo Lite and Wikipedia need no
 * scripts. */
static const web_engine_t k_engines[] = {
    {"duckduckgo", "DuckDuckGo", "https://lite.duckduckgo.com/lite/?q=%s"},
    {"wikipedia", "Wikipedia", "https://en.wikipedia.org/w/index.php?search=%s"},
    {"bing", "Bing", "https://www.bing.com/search?q=%s"},
    {"google", "Google", "https://www.google.com/search?gbv=1&q=%s"},
};
#define WEB_ENGINES (int)(sizeof(k_engines) / sizeof(k_engines[0]))
static char s_open_query[512]; /* search to run when Web next opens */

static int web_engine_index(void) {
    char id[32] = "";
    mos_svc_settings_get("web.search", id, sizeof(id));
    if (strcmp(id, "custom") == 0) {
        char custom[256] = "";
        if (mos_svc_settings_get("web.search_custom", custom, sizeof(custom)) && strstr(custom, "%s")) {
            return WEB_ENGINES;
        }
    }
    for (int i = 0; i < WEB_ENGINES; ++i) {
        if (strcmp(id, k_engines[i].id) == 0) return i;
    }
    return 0;
}

static const char* web_engine_name(int index) {
    return index < WEB_ENGINES ? k_engines[index].name : "Custom";
}

/* Build the search address for some words with the chosen engine. */
static bool web_search_url(const char* words, char* out, size_t cap) {
    char tmpl[256];
    const int idx = web_engine_index();
    if (idx < WEB_ENGINES) {
        snprintf(tmpl, sizeof(tmpl), "%s", k_engines[idx].url);
    } else if (!mos_svc_settings_get("web.search_custom", tmpl, sizeof(tmpl))) {
        return false;
    }
    const char* mark = strstr(tmpl, "%s");
    if (!mark) return false;
    size_t n = 0;
    for (const char* c = tmpl; c < mark && n + 1 < cap; ++c) out[n++] = *c;
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char* c = (const unsigned char*)words; *c && n + 4 < cap; ++c) {
        if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
            *c == '-' || *c == '_' || *c == '.' || *c == '~') {
            out[n++] = (char)*c;
        } else if (*c == ' ') {
            out[n++] = '+';
        } else {
            out[n++] = '%';
            out[n++] = hex[*c >> 4];
            out[n++] = hex[*c & 15];
        }
    }
    for (const char* c = mark + 2; *c && n + 1 < cap; ++c) out[n++] = *c;
    out[n] = '\0';
    return true;
}

/* An address has no spaces and a dot (or a scheme, or localhost); anything
 * else typed into the address bar is a search. */
static bool web_looks_like_address(const char* text) {
    if (!text || !text[0] || strchr(text, ' ')) return false;
    if (strstr(text, "://") || strncmp(text, "localhost", 9) == 0) return true;
    return strchr(text, '.') != NULL;
}

void mos_shell_web_search(const char* words) {
    snprintf(s_open_query, sizeof(s_open_query), "%s", words ? words : "");
}

static int s_page_index = 0;
static int s_page_count = 1;

static lv_obj_t* s_url_ta = NULL;
static lv_obj_t* s_status = NULL;

static char* block_text(const mos_web_html_block_t* b, char* buf, size_t cap) {
    if (!b || !buf || cap == 0) return buf;
    uint32_t off = b->text_offset;
    uint32_t len = b->text_length;
    if (off + len > s_web->model.doc.text_len) {
        if (off >= s_web->model.doc.text_len) { buf[0] = '\0'; return buf; }
        len = s_web->model.doc.text_len - off;
    }
    if (len + 1 > cap) len = cap - 1;
    memcpy(buf, s_web->model.doc.text + off, len);
    buf[len] = '\0';
    return buf;
}

static mos_net_err_t web_fetch_adapter(void* ctx, const char* url, uint32_t timeout_ms,
                                       mos_net_fetch_cancel_t* cancel,
                                       mos_net_fetch_data_cb_t cb, void* cb_ctx,
                                       mos_net_fetch_result_t* out) {
    (void)ctx;
    return mos_net_fetch_get(url, timeout_ms, cancel, cb, cb_ctx, out);
}

static mos_web_html_link_status_t resolve_for_web(void* ctx, const char* base, const char* href,
                                                  char* out, size_t cap) {
    (void)ctx;
    mos_net_err_t err = mos_net_fetch_resolve_link(base, href, out, cap);
    if (err == MOS_NET_OK) return MOS_WEB_HTML_LINK_OK;
    if (err == MOS_NET_ERR_DENIED) return MOS_WEB_HTML_LINK_DENIED;
    return MOS_WEB_HTML_LINK_INVALID;
}

static int resolve_for_site(void* ctx, const char* base, const char* href, char* out, size_t cap) {
    (void)ctx;
    mos_net_err_t err = mos_net_fetch_resolve_link(base, href, out, cap);
    if (err == MOS_NET_OK) return MOS_WEB_SITE_LINK_OK;
    if (err == MOS_NET_ERR_DENIED) return MOS_WEB_SITE_LINK_DENIED;
    return MOS_WEB_SITE_LINK_INVALID;
}

/* Worker thread: no LVGL here. Layout waits for the UI thread. */
static void web_body_cb(void* ctx, const mos_web_page_t* page, const char* body, size_t len) {
    (void)ctx;
    if (page->result.content != MOS_NET_CONTENT_HTML) return;
    if (!s_web->site) s_web->site = mos_web_site_create();
    if (s_web->site)
        s_web->site_ok = mos_web_site_build(s_web->site, body, len, page->url, resolve_for_site, NULL);
}

static void web_worker(void* arg) {
    (void)arg;
    s_web->site_ok = false;
    mos_web_page_init(&s_web->model, s_web->text, WEB_TEXT_CAP, s_web->blocks, WEB_BLOCK_CAP,
                      s_web->links, WEB_LINK_CAP, s_web->spans, WEB_SPAN_CAP);
    s_load_err = mos_web_load_ex(&s_web->model, s_worker_url, 30000, &s_cancel, web_fetch_adapter,
                                 NULL, resolve_for_web, NULL, web_body_cb, NULL);
    atomic_store_explicit(&s_completed, true, memory_order_release);
}

#if defined(ESP_PLATFORM)
/* Fetch and parse only. Keep flash writes on internal-stack tasks. */
static void web_fetch_task(void* arg) {
    web_worker(arg);
    ESP_LOGI("mos_web", "stack_free_min=%u", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    vTaskDeleteWithCaps(NULL);
}
#endif

static bool start_web_worker(void) {
#if defined(ESP_PLATFORM)
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    if (xTaskCreatePinnedToCoreWithCaps(web_fetch_task, "mos_web", 48 * 1024, NULL,
                                        3, NULL, tskNO_AFFINITY, caps) == pdPASS) return true;
    ESP_LOGE("mos_web", "worker failed largest_psram=%u largest_internal=%u",
             (unsigned)heap_caps_get_largest_free_block(caps),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return false;
#else
    return mos_shell_worker_start(web_worker, "mos_web", 32768, NULL);
#endif
}

/* ---- site view ---------------------------------------------------------- */

static const lv_font_t* const k_site_fonts[] = {&mos_font_16, &mos_font_20, &mos_font_24,
                                                &mos_font_28, &mos_font_36};
static const int k_site_px[] = {16, 20, 24, 28, 36};
#define WEB_SITE_FONTS (int)(sizeof(k_site_px) / sizeof(k_site_px[0]))
#define WEB_SITE_OBJECTS 400
static char s_site_buf[1024]; /* UI thread only */

static const char* site_cstr(const char* text, size_t len) {
    if (len >= sizeof(s_site_buf)) len = sizeof(s_site_buf) - 1;
    memcpy(s_site_buf, text, len);
    s_site_buf[len] = 0;
    return s_site_buf;
}

static int site_measure(void* ctx, int font, const char* text, size_t len) {
    (void)ctx;
    lv_point_t size;
    lv_text_get_size(&size, site_cstr(text, len), k_site_fonts[font], 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    return size.x;
}

static bool web_site_active(void) {
    return s_site_view && s_web->site_ok && mos_web_site_item_count(s_web->site) > 0;
}

static void web_site_layout(void) {
    if (!s_web->site_ok) return;
    mos_web_site_font_t fonts[WEB_SITE_FONTS];
    for (int i = 0; i < WEB_SITE_FONTS; ++i) {
        fonts[i].px = k_site_px[i];
        fonts[i].line_height = lv_font_get_line_height(k_site_fonts[i]);
        fonts[i].base_line = k_site_fonts[i]->base_line;
    }
    mos_web_site_layout(s_web->site, WEB_BODY_WIDTH, WEB_BODY_HEIGHT, fonts, WEB_SITE_FONTS,
                        site_measure, NULL);
}

static void site_link_cb(lv_event_t* e) {
    int link = (int)(intptr_t)lv_event_get_user_data(e);
    const char* url = mos_web_site_link_url(s_web->site, link);
    if (url && url[0]) {
        mos_shell_web_load_url(url);
        return;
    }
    mos_ui_toast(mos_web_site_link_status(s_web->site, link) == MOS_WEB_SITE_LINK_DENIED
                     ? "Link denied by policy" : "Link not openable");
}

static lv_obj_t* site_box(lv_obj_t* body, const mos_web_site_item_t* it, int32_t top) {
    lv_obj_t* o = mos_obj(body);
    lv_obj_set_pos(o, it->x, it->y - top);
    lv_obj_set_size(o, it->w, it->h > 0 ? it->h : 1);
    return o;
}

/* One page: fills and frames first, then rules and text on top. */
static void web_site_draw(lv_obj_t* body, int page) {
    const mos_web_site_t* site = s_web->site;
    const int32_t top = mos_web_site_page_top(site, page), bottom = mos_web_site_page_bottom(site, page);
    const int count = mos_web_site_item_count(site);
    int objects = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < count && objects < WEB_SITE_OBJECTS; ++i) {
            const mos_web_site_item_t* it = mos_web_site_item(site, i);
            const bool box = it->kind == MOS_WEB_SITE_FILL || it->kind == MOS_WEB_SITE_FRAME;
            if (box != (pass == 0)) continue;
            if (box ? (it->y + it->h <= top || it->y >= bottom) : (it->y < top || it->y >= bottom)) continue;
            const lv_color_t ink = it->flags & MOS_WEB_SITE_INVERT ? lv_color_white() : lv_color_black();
            ++objects;
            if (it->kind == MOS_WEB_SITE_FILL || it->kind == MOS_WEB_SITE_RULE) {
                lv_obj_t* o = site_box(body, it, top);
                lv_obj_set_style_bg_color(o, ink, 0);
                lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
            } else if (it->kind == MOS_WEB_SITE_FRAME) {
                lv_obj_t* o = site_box(body, it, top);
                lv_obj_set_style_border_width(o, 1, 0);
                lv_obj_set_style_border_color(o, lv_color_black(), 0);
                lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
            } else {
                lv_obj_t* l = mos_label(body, site_cstr(mos_web_site_text(site, it), it->len),
                                        k_site_fonts[it->font]);
                lv_obj_set_pos(l, it->x, it->y - top);
                if (it->flags & MOS_WEB_SITE_INVERT) lv_obj_set_style_text_color(l, ink, 0);
                if (it->flags & (MOS_WEB_SITE_UNDERLINE | MOS_WEB_SITE_STRIKE))
                    lv_obj_set_style_text_decor(l, it->flags & MOS_WEB_SITE_STRIKE
                                                       ? LV_TEXT_DECOR_STRIKETHROUGH : LV_TEXT_DECOR_UNDERLINE, 0);
                if (it->link >= 0) {
                    lv_obj_add_flag(l, LV_OBJ_FLAG_CLICKABLE);
                    lv_obj_set_ext_click_area(l, 6);
                    lv_obj_add_event_cb(l, site_link_cb, LV_EVENT_CLICKED, (void*)(intptr_t)it->link);
                }
            }
        }
    }
}

static void web_show_error(const char* reason);

static void cancel_cb(lv_event_t* e) {
    (void)e;
    if (s_discard) {
        snprintf(s_pending_url, sizeof(s_pending_url), "%s", s_queued_url);
        s_target = -1;
        s_queued_url[0] = 0;
        web_show_error("Cancelled");
    } else {
        mos_net_fetch_cancel(&s_cancel);
    }
}

static void web_show_loading(const char* url) {
    if (!s_page) return;
    lv_obj_clean(s_page);
    s_url_ta = NULL;
    s_status = NULL;
    lv_obj_t* t = mos_label(s_page, "Web", mos_font_title());
    lv_obj_set_pos(t, MOS_MARGIN, MOS_MARGIN);
    char buf[256];
    snprintf(buf, sizeof(buf), "Loading %s", url ? url : "");
    lv_obj_t* st = mos_label(s_page, buf, mos_font_body());
    lv_obj_set_pos(st, MOS_MARGIN, MOS_MARGIN + 60);
    s_status = st;
    lv_obj_t* cancel = mos_obj(s_page);
    mos_card_style(cancel, 8, 1);
    lv_obj_add_flag(cancel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(cancel, MOS_MARGIN, MOS_MARGIN + 120);
    lv_obj_set_size(cancel, 120, 48);
    lv_obj_t* cl = mos_label(cancel, "Cancel", mos_font_body());
    lv_obj_center(cl);
    lv_obj_add_event_cb(cancel, cancel_cb, LV_EVENT_CLICKED, NULL);
}

/* Return a single UTF-8 line fragment. Only the scratch buffer is bounded,
 * never the length of a paragraph. Leave a whole word for the next line
 * when possible, splitting long unbroken tokens at code point boundaries. */
static size_t web_fragment(const char* text, size_t len, int available,
                           char* buf, size_t cap, int* width) {
    size_t lo = 0, hi = len < cap ? len : cap - 1;
    const char* newline = memchr(text, '\n', hi);
    if (newline) hi = (size_t)(newline - text);
    memcpy(buf, text, hi);
    while (lo < hi) {
        size_t mid = lo + (hi - lo + 1) / 2;
        size_t n = mid;
        while (n < len && ((unsigned char)text[n] & 0xc0) == 0x80) ++n;
        if (n > hi) {
            hi = mid - 1;
            continue;
        }
        buf[n] = 0;
        lv_point_t size;
        lv_text_get_size(&size, buf, mos_font_body(), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (n < hi) buf[n] = text[n];
        if (size.x > available) hi = mid - 1;
        else lo = n;
    }
    if (lo < len && text[lo] != '\n') {
        size_t space = lo;
        while (space && text[space - 1] != ' ') --space;
        if (space) lo = space;
        else if (available < WEB_BODY_WIDTH) return 0;
    }
    if (!lo && *text != '\n') {
        lo = 1;
        /* Stop at the buffer: malformed text can carry any run of continuation bytes. */
        while (lo < len && lo < cap - 1 && ((unsigned char)text[lo] & 0xc0) == 0x80) ++lo;
    }
    buf[lo] = 0;
    lv_point_t size;
    lv_text_get_size(&size, buf, mos_font_body(), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    *width = size.x;
    return lo;
}

static void web_link_label(lv_obj_t* label, const mos_web_html_link_t* link) {
    lv_obj_set_style_text_decor(label, LV_TEXT_DECOR_UNDERLINE, 0);
    lv_obj_add_flag(label, LV_OBJ_FLAG_CLICKABLE);
    if (link->status == MOS_WEB_HTML_LINK_OK)
        lv_obj_add_event_cb(label, seg_click_cb, LV_EVENT_CLICKED, (void*)link->url);
    else
        lv_obj_add_event_cb(label, seg_denied_cb, LV_EVENT_CLICKED, (void*)(intptr_t)link->status);
}

/* Measure and draw with the same line and object budget. */
static web_cursor_t web_layout(web_cursor_t pos, lv_obj_t* body) {
    const mos_web_html_document_t* doc = &s_web->model.doc;
    int x = 0, y = 0, labels = 0;
    const int line = lv_font_get_line_height(mos_font_body()) + 4;
    while (pos.block < doc->block_count) {
        const mos_web_html_block_t* b = &doc->blocks[pos.block];
        if (pos.offset >= b->text_length) {
            ++pos.block;
            pos.offset = 0;
            y += (x ? line : 0) + 8;
            x = 0;
            continue;
        }
        if (labels >= 64 || y + line > WEB_BODY_HEIGHT) break;
        uint32_t end = b->text_length;
        const mos_web_html_link_t* link = NULL;
        while (pos.span < doc->span_count) {
            const mos_web_html_span_t* s = &doc->spans[pos.span];
            if (s->block > pos.block) break;
            if (s->block < pos.block || s->text_offset + s->text_length <= pos.offset) {
                ++pos.span;
                continue;
            }
            if (s->text_offset > pos.offset) end = s->text_offset;
            else {
                end = s->text_offset + s->text_length;
                if (s->link < doc->link_count) link = &doc->links[s->link];
            }
            if (end > b->text_length) end = b->text_length;
            break;
        }
        const char* text = doc->text + b->text_offset + pos.offset;
        char buf[256];
        int width = 0;
        size_t n = web_fragment(text, end - pos.offset, WEB_BODY_WIDTH - x, buf, sizeof(buf), &width);
        if (n && body) {
            lv_obj_t* label = mos_label(body, buf, mos_font_body());
            lv_obj_set_pos(label, x, y);
            if (link) web_link_label(label, link);
        }
        if (n) ++labels;
        pos.offset += n;
        x += width;
        if (pos.offset < end || x >= WEB_BODY_WIDTH) {
            if (pos.offset < end && text[n] == '\n') ++pos.offset;
            x = 0;
            y += line;
        }
    }
    return pos;
}

static void web_compute_pages(void) {
    web_cursor_t pos = {0};
    s_reader_pages = 0;
    do {
        if (s_reader_pages < WEB_BLOCK_CAP) s_web->starts[s_reader_pages] = pos;
        ++s_reader_pages;
        pos = web_layout(pos, NULL);
    } while (pos.block < s_web->model.doc.block_count);
}

/* The current page title: the site's <title>, else the first heading. */
static void web_page_title(char* title, size_t cap) {
    title[0] = '\0';
    if (s_web->site_ok && mos_web_site_title(s_web->site)[0]) {
        snprintf(title, cap, "%s", mos_web_site_title(s_web->site));
        return;
    }
    for (int i = 0; i < (int)s_web->model.doc.block_count; ++i) {
        if (s_web->model.doc.blocks[i].heading_level > 0) {
            block_text(&s_web->model.doc.blocks[i], title, cap);
            return;
        }
    }
}

static void web_show_article(void) {
    if (!s_page) return;
    lv_obj_clean(s_page);
    s_url_ta = NULL;
    s_status = NULL;
    lv_obj_t* title = mos_label(s_page, s_web->model.url[0] ? s_web->model.url : "Web",
                                mos_font_title());
    lv_obj_set_pos(title, MOS_MARGIN, MOS_MARGIN);

    const bool site = web_site_active();
    s_page_count = site ? mos_web_site_page_count(s_web->site) : s_reader_pages;
    if (s_page_count < 1) s_page_count = 1;
    if (s_page_index >= s_page_count) s_page_index = s_page_count - 1;
    if (s_web->stack.count) s_web->stack.entries[s_web->stack.cursor].page_index = s_page_index;
    lv_obj_t* body = mos_obj(s_page);
    lv_obj_set_pos(body, MOS_MARGIN, MOS_MARGIN + 60);
    lv_obj_set_size(body, WEB_BODY_WIDTH, WEB_BODY_HEIGHT);
    if (site) {
        web_site_draw(body, s_page_index);
    } else {
        /* Extremely long preformatted input can exceed the cursor cache. */
        int cached = s_page_index < WEB_BLOCK_CAP ? s_page_index : WEB_BLOCK_CAP - 1;
        web_cursor_t start = s_web->starts[cached];
        for (int i = cached; i < s_page_index; ++i) start = web_layout(start, NULL);
        web_layout(start, body);
        if (s_web->model.doc.block_count == 0) {
            lv_obj_t* nt = mos_label(body, "No readable text", mos_font_body());
            lv_obj_set_pos(nt, 0, 0);
        }
    }

    const bool truncated = s_web->model.result.truncated ||
                           (site ? mos_web_site_truncated(s_web->site)
                                 : (s_web->model.doc.flags & MOS_WEB_HTML_DOC_TRUNCATED_OUTPUT) != 0);
    char info[128];
    snprintf(info, sizeof(info), "Page %d/%d%s", s_page_index + 1, s_page_count,
             truncated ? " (truncated)" : "");
    lv_obj_t* footer = mos_label(s_page, info, mos_font_caption());
    lv_obj_set_pos(footer, MOS_MARGIN, MOS_MARGIN + 780);
    s_status = footer;

    /* Prev/Next */
    if (s_page_index > 0) {
        lv_obj_t* prev = mos_obj(s_page);
        mos_card_style(prev, 8, 1);
        lv_obj_add_flag(prev, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(prev, MOS_MARGIN, MOS_MARGIN + 830);
        lv_obj_set_size(prev, 120, 44);
        lv_obj_t* pl = mos_label(prev, "Prev", mos_font_body());
        lv_obj_center(pl);
        lv_obj_add_event_cb(prev, prev_cb, LV_EVENT_CLICKED, NULL);
    }
    if (s_page_index + 1 < s_page_count) {
        lv_obj_t* next = mos_obj(s_page);
        mos_card_style(next, 8, 1);
        lv_obj_add_flag(next, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(next, MOS_MARGIN + 140, MOS_MARGIN + 830);
        lv_obj_set_size(next, 120, 44);
        lv_obj_t* nl = mos_label(next, "Next", mos_font_body());
        lv_obj_center(nl);
        lv_obj_add_event_cb(next, next_cb, LV_EVENT_CLICKED, NULL);
    }
    /* Links button */
    lv_obj_t* links = mos_obj(s_page);
    mos_card_style(links, 8, 1);
    lv_obj_add_flag(links, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(links, MOS_MARGIN + 280, MOS_MARGIN + 830);
    lv_obj_set_size(links, 120, 44);
    lv_obj_t* ll = mos_label(links, "Links", mos_font_body());
    lv_obj_center(ll);
    lv_obj_add_event_cb(links, links_btn_cb, LV_EVENT_CLICKED, NULL);

    /* Site / Reader toggle, offered only when the page has a site layout */
    if (s_web->site_ok && mos_web_site_item_count(s_web->site) > 0) {
        lv_obj_t* view = mos_obj(s_page);
        mos_card_style(view, 8, 1);
        lv_obj_add_flag(view, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(view, MOS_MARGIN + 420, MOS_MARGIN + 830);
        lv_obj_set_size(view, 140, 44);
        lv_obj_t* vl = mos_label(view, site ? "Reader" : "Site", mos_font_body());
        lv_obj_center(vl);
        lv_obj_add_event_cb(view, view_cb, LV_EVENT_CLICKED, NULL);
    }

    /* Back / Forward / Reload / Bookmark */
    lv_obj_t* bback = mos_obj(s_page);
    mos_card_style(bback, 8, 1);
    lv_obj_add_flag(bback, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(bback, MOS_MARGIN, MOS_MARGIN + 890);
    lv_obj_set_size(bback, 90, 40);
    lv_obj_t* bbl = mos_label(bback, "Back", mos_font_body());
    lv_obj_center(bbl);
    lv_obj_add_event_cb(bback, back_nav_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t* bfwd = mos_obj(s_page);
    mos_card_style(bfwd, 8, 1);
    lv_obj_add_flag(bfwd, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(bfwd, MOS_MARGIN + 100, MOS_MARGIN + 890);
    lv_obj_set_size(bfwd, 90, 40);
    lv_obj_t* bfl = mos_label(bfwd, "Fwd", mos_font_body());
    lv_obj_center(bfl);
    lv_obj_add_event_cb(bfwd, fwd_nav_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t* breload = mos_obj(s_page);
    mos_card_style(breload, 8, 1);
    lv_obj_add_flag(breload, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(breload, MOS_MARGIN + 200, MOS_MARGIN + 890);
    lv_obj_set_size(breload, 100, 40);
    lv_obj_t* brl = mos_label(breload, "Reload", mos_font_body());
    lv_obj_center(brl);
    lv_obj_add_event_cb(breload, reload_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t* bmk = mos_obj(s_page);
    mos_card_style(bmk, 8, 1);
    lv_obj_add_flag(bmk, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(bmk, MOS_MARGIN + 310, MOS_MARGIN + 890);
    lv_obj_set_size(bmk, 120, 40);
    lv_obj_t* bml = mos_label(bmk, "Bookmark", mos_font_caption());
    lv_obj_center(bml);
    lv_obj_add_event_cb(bmk, bookmark_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t* baddr = mos_obj(s_page);
    mos_card_style(baddr, 8, 1);
    lv_obj_add_flag(baddr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(baddr, MOS_MARGIN + 440, MOS_MARGIN + 890);
    lv_obj_set_size(baddr, 180, 40);
    lv_obj_t* bal = mos_label(baddr, "Address", mos_font_body());
    lv_obj_center(bal);
    lv_obj_add_event_cb(baddr, address_btn_cb, LV_EVENT_CLICKED, NULL);
}

static void address_btn_cb(lv_event_t* e) {
    (void)e;
    web_show_address();
    mos_display_request_full();
}

static void prev_cb(lv_event_t* e) { (void)e; if (s_page_index > 0) { --s_page_index; web_show_article(); mos_display_request_refresh(MOS_HAL_REFRESH_FAST); } }
static void next_cb(lv_event_t* e) { (void)e; if (s_page_index + 1 < s_page_count) { ++s_page_index; web_show_article(); mos_display_request_refresh(MOS_HAL_REFRESH_FAST); } }
static void links_btn_cb(lv_event_t* e) { (void)e; mos_shell_web_show_links(); }
static void view_cb(lv_event_t* e) {
    (void)e;
    s_site_view = !s_site_view;
    s_page_index = 0;
    web_show_article();
    mos_display_request_full();
}

static void web_restore(int target) {
    if (target >= 0 && target < s_web->stack.count)
        web_navigate(s_web->stack.entries[target].url, target);
}

static void back_nav_cb(lv_event_t* e) { (void)e; web_restore(s_web->stack.cursor - 1); }
static void fwd_nav_cb(lv_event_t* e) { (void)e; web_restore(s_web->stack.cursor + 1); }
static void reload_cb(lv_event_t* e) { (void)e; web_restore(s_web->stack.cursor); }

static void bookmark_cb(lv_event_t* e) {
    (void)e;
    char title[128];
    web_page_title(title, sizeof(title));
    if (!title[0]) snprintf(title, sizeof(title), "%.120s", s_pending_url);
    mos_web_bookmarks_add(&s_web->bookmarks, s_pending_url, title);
    web_save_bookmarks();
    mos_ui_toast("Bookmarked");
}

static void seg_click_cb(lv_event_t* e) {
    const char* url = (const char*)lv_event_get_user_data(e);
    if (url && url[0]) mos_shell_web_load_url(url);
}
static void seg_denied_cb(lv_event_t* e) {
    intptr_t st = (intptr_t)lv_event_get_user_data(e);
    const char* msg = "Link not openable";
    if (st == MOS_WEB_HTML_LINK_DENIED) msg = "Link denied by policy";
    else if (st == MOS_WEB_HTML_LINK_INVALID) msg = "Link invalid";
    else if (st == MOS_WEB_HTML_LINK_TOO_LONG) msg = "Link too long";
    mos_ui_toast(msg);
}
static void links_back_cb(lv_event_t* e) { (void)e; web_show_article(); }

static void link_open_cb(lv_event_t* e) {
    const char* url = (const char*)lv_event_get_user_data(e);
    if (url && url[0]) mos_shell_web_load_url(url);
}

void mos_shell_web_show_links(void) {
    if (!s_page || s_busy) return;
    lv_obj_clean(s_page);
    s_url_ta = NULL;
    s_status = NULL;
    lv_obj_t* t = mos_label(s_page, "Links", mos_font_title());
    lv_obj_set_pos(t, MOS_MARGIN, MOS_MARGIN);
    int y = MOS_MARGIN + 60;
    char buf[256];
    for (uint32_t i = 0; i < s_web->model.doc.link_count; ++i) {
        mos_web_html_link_t* lk = &s_web->model.doc.links[i];
        const char* status = (lk->status == MOS_WEB_HTML_LINK_OK) ? "OK" :
                             (lk->status == MOS_WEB_HTML_LINK_DENIED) ? "DENIED" :
                             (lk->status == MOS_WEB_HTML_LINK_TOO_LONG) ? "TOO_LONG" : "INVALID";
        snprintf(buf, sizeof(buf), "%u. [%s] %.200s", (unsigned)i, status,
                 lk->status == MOS_WEB_HTML_LINK_OK ? lk->url : "(not openable)");
        lv_obj_t* row = mos_label(s_page, buf, mos_font_body());
        lv_obj_set_pos(row, MOS_MARGIN, y);
        lv_obj_set_width(row, 684 - 2 * MOS_MARGIN);
        if (lk->status == MOS_WEB_HTML_LINK_OK) {
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            /* store url in a static? use link's url pointer */
            lv_obj_add_event_cb(row, link_open_cb, LV_EVENT_CLICKED, (void*)lk->url);
        }
        y += 34;
        if (y > 1100) break;
    }
    if (s_web->model.doc.link_count == 0) {
        lv_obj_t* none = mos_label(s_page, "No links", mos_font_body());
        lv_obj_set_pos(none, MOS_MARGIN, MOS_MARGIN + 60);
    }
    /* Back to article */
    lv_obj_t* back = mos_obj(s_page);
    mos_card_style(back, 8, 1);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(back, MOS_MARGIN, 1120);
    lv_obj_set_size(back, 120, 44);
    lv_obj_t* bl = mos_label(back, "Back", mos_font_body());
    lv_obj_center(bl);
    lv_obj_add_event_cb(back, links_back_cb, LV_EVENT_CLICKED, NULL);
}



static void web_show_error(const char* reason) {
    if (!s_page) return;
    lv_obj_clean(s_page);
    s_url_ta = NULL;
    s_status = NULL;
    lv_obj_t* t = mos_label(s_page, "Web", mos_font_title());
    lv_obj_set_pos(t, MOS_MARGIN, MOS_MARGIN);
    char buf[256];
    snprintf(buf, sizeof(buf), "Error: %s", reason ? reason : "unknown");
    lv_obj_t* st = mos_label(s_page, buf, mos_font_body());
    lv_obj_set_pos(st, MOS_MARGIN, MOS_MARGIN + 60);
    s_status = st;
    lv_obj_t* retry = mos_obj(s_page);
    mos_card_style(retry, 8, 1);
    lv_obj_add_flag(retry, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(retry, MOS_MARGIN, MOS_MARGIN + 120);
    lv_obj_set_size(retry, 120, 44);
    lv_obj_t* rl = mos_label(retry, "Retry", mos_font_body());
    lv_obj_center(rl);
    lv_obj_add_event_cb(retry, retry_cb, LV_EVENT_CLICKED, NULL);
}

static void retry_cb(lv_event_t* e) { (void)e; web_navigate(s_pending_url, s_target); }



bool mos_shell_web_open(void) {
    if (s_page) return true;
    s_target = -1;
    lv_obj_t* root = mos_shell_app_root();
    if (!root) return false;
    if (!s_web) {
        s_web = heap_caps_malloc(sizeof(*s_web), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_web) {
            mos_ui_toast("Not enough memory for Web");
            return false;
        }
        s_web->site = NULL;
        s_web->site_ok = false;
    }
    s_page = root;
    mos_web_stack_init(&s_web->stack);
    mos_web_history_init(&s_web->history);
    mos_web_bookmarks_init(&s_web->bookmarks);
    web_load_history();
    web_load_bookmarks();
    web_show_address();
    char home[256] = "";
    if (s_open_query[0]) {
        char url[512];
        const bool ok = web_search_url(s_open_query, url, sizeof(url));
        s_open_query[0] = '\0';
        if (ok) web_navigate(url, -1);
    } else if (mos_svc_settings_get("web.home", home, sizeof(home)) && home[0]) {
        web_navigate(home, -1);
    }
    return true;
}

static void web_button(const char* text, int x, int y, int w, lv_event_cb_t cb, void* data) {
    lv_obj_t* b = mos_obj(s_page);
    mos_card_style(b, 8, 1);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, 48);
    lv_obj_t* l = mos_label(b, text, mos_font_body());
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, data);
}

static const char* address_text(void) {
    const char* t = s_url_ta ? lv_textarea_get_text(s_url_ta) : NULL;
    return t ? t : "";
}

/* Tap to switch to the next engine (the custom one is in the cycle once added). */
static void engine_cb(lv_event_t* e) {
    (void)e;
    char custom[256] = "";
    const bool has_custom = mos_svc_settings_get("web.search_custom", custom, sizeof(custom)) &&
                            strstr(custom, "%s");
    int next = web_engine_index() + 1;
    if (next > WEB_ENGINES || (next == WEB_ENGINES && !has_custom)) next = 0;
    mos_svc_settings_set("web.search", next < WEB_ENGINES ? k_engines[next].id : "custom");
    web_show_address();
    mos_display_request_refresh(MOS_HAL_REFRESH_FAST);
}

static void add_engine_cb(lv_event_t* e) {
    (void)e;
    const char* t = address_text();
    if (!strstr(t, "%s") || !strstr(t, "://")) {
        mos_ui_toast("Type the engine's search address with %s for the words, e.g. "
                     "https://search.example/?q=%s");
        return;
    }
    mos_svc_settings_set("web.search_custom", t);
    mos_svc_settings_set("web.search", "custom");
    mos_ui_toast("Search engine added");
    web_show_address();
    mos_display_request_refresh(MOS_HAL_REFRESH_FAST);
}

/* The address in the bar becomes the page Web opens with; an empty bar clears it. */
static void home_cb(lv_event_t* e) {
    (void)e;
    const char* t = address_text();
    if (!t[0]) {
        mos_svc_settings_set("web.home", "");
        mos_ui_toast("Home page cleared");
    } else {
        char norm[256];
        if (!web_looks_like_address(t) || mos_web_normalize_url(t, norm, sizeof(norm)) != MOS_NET_OK) {
            mos_ui_toast("Type a web address first, then tap Set home");
            return;
        }
        mos_svc_settings_set("web.home", norm);
        mos_ui_toast("Home page set");
    }
    web_show_address();
    mos_display_request_refresh(MOS_HAL_REFRESH_FAST);
}

static void saved_item_cb(lv_event_t* e) {
    const char* url = (const char*)lv_event_get_user_data(e);
    if (url && url[0]) mos_shell_web_load_url(url);
}

static int web_saved_list(const char* heading, int y, bool bookmarks) {
    lv_obj_t* t = mos_label(s_page, heading, mos_font_caption());
    lv_obj_set_pos(t, MOS_MARGIN, y);
    y += 28;
    const int count = bookmarks ? mos_web_bookmarks_count(&s_web->bookmarks)
                                : mos_web_history_count(&s_web->history);
    for (int i = 0; i < count && i < 5; ++i) {
        const mos_web_history_item_t* it = bookmarks ? mos_web_bookmarks_get(&s_web->bookmarks, i)
                                                     : mos_web_history_get(&s_web->history, i);
        if (!it) break;
        lv_obj_t* row = mos_obj(s_page);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(row, MOS_MARGIN, y);
        lv_obj_set_size(row, 684 - 2 * MOS_MARGIN, 40);
        lv_obj_t* l = mos_label(row, it->title[0] ? it->title : it->url, mos_font_body());
        lv_obj_set_width(l, 684 - 2 * MOS_MARGIN);
        lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_pos(l, 0, 4);
        lv_obj_add_event_cb(row, saved_item_cb, LV_EVENT_CLICKED, (void*)it->url);
        y += 42;
    }
    return y + 8;
}

/* The address bar: type an address or words to search, plus the search
 * engine, home page, history and bookmarks. */
static void web_show_address(void) {
    if (!s_page) return;
    lv_obj_clean(s_page);
    lv_obj_t* t = mos_label(s_page, "Web", mos_font_title());
    lv_obj_set_pos(t, MOS_MARGIN, MOS_MARGIN);
    s_url_ta = lv_textarea_create(s_page);
    lv_obj_set_pos(s_url_ta, MOS_MARGIN, MOS_MARGIN + 60);
    lv_obj_set_size(s_url_ta, 684 - 2 * MOS_MARGIN, 48);
    lv_textarea_set_one_line(s_url_ta, true);
    lv_textarea_set_placeholder_text(s_url_ta, "Address or words to search");
    lv_textarea_set_text(s_url_ta, "");
    web_button("Go", MOS_MARGIN, MOS_MARGIN + 120, 100, go_cb, NULL);
    char engine[64];
    snprintf(engine, sizeof(engine), "Search: %s", web_engine_name(web_engine_index()));
    web_button(engine, MOS_MARGIN + 110, MOS_MARGIN + 120, 300, engine_cb, NULL);
    web_button("Add engine", MOS_MARGIN + 420, MOS_MARGIN + 120, 216, add_engine_cb, NULL);
    char home[256] = "";
    mos_svc_settings_get("web.home", home, sizeof(home));
    web_button("Set home", MOS_MARGIN, MOS_MARGIN + 178, 200, home_cb, NULL);
    char home_line[300];
    snprintf(home_line, sizeof(home_line), "Home: %s", home[0] ? home : "none");
    lv_obj_t* hl = mos_label(s_page, home_line, mos_font_caption());
    lv_obj_set_width(hl, 684 - 2 * MOS_MARGIN - 220);
    lv_label_set_long_mode(hl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_pos(hl, MOS_MARGIN + 220, MOS_MARGIN + 192);
    s_status = mos_label(s_page, "Type an address, or words to search", mos_font_body());
    lv_obj_set_pos(s_status, MOS_MARGIN, MOS_MARGIN + 240);
    int y = web_saved_list("Bookmarks", MOS_MARGIN + 284, true);
    web_saved_list("History", y, false);
    lv_obj_t* kb = mos_keyboard_create(s_page);
    lv_obj_set_size(kb, 684, mos_keyboard_height(lv_obj_get_height(s_page)));
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(kb, s_url_ta);
    lv_obj_add_event_cb(kb, kb_ready_cb, LV_EVENT_READY, NULL);
}

static void kb_ready_cb(lv_event_t* e) {
    (void)e;
    mos_shell_web_load_url(NULL);
}
static void go_cb(lv_event_t* e) {
    (void)e;
    mos_shell_web_load_url(NULL);
}

bool mos_shell_web_visible(void) { return s_page != NULL; }

void mos_shell_web_close(void) {
    if (!s_page) return;
    s_page = NULL;
    s_url_ta = NULL;
    s_status = NULL;
    s_queued_url[0] = 0;
    if (s_busy) {
        s_discard = true;
        mos_net_fetch_cancel(&s_cancel);
    } else {
        web_release();
    }
}

void mos_shell_web_poll(void) {
    if (!s_busy) return;
    if (!atomic_load_explicit(&s_completed, memory_order_acquire)) return;
    s_busy = false;
    if (s_discard) {
        s_discard = false;
        web_release();
        if (s_page && s_queued_url[0]) {
            web_navigate(s_queued_url, -1);
            s_queued_url[0] = 0;
        }
        return;
    }
    if (!s_page) return;
    if (s_load_err == MOS_NET_OK || s_load_err == MOS_NET_ERR_TOO_LARGE) {
        if (s_target < 0) mos_web_stack_push(&s_web->stack, s_pending_url, 0);
        else s_web->stack.cursor = s_target;
        s_page_index = s_web->stack.entries[s_web->stack.cursor].page_index;
        web_compute_pages();
        web_site_layout();
        char title[128];
        web_page_title(title, sizeof(title));
        if (!title[0]) snprintf(title, sizeof(title), "%.120s", s_pending_url);
        mos_web_history_add(&s_web->history, s_pending_url, title);
        web_save_history();
        web_show_article();
        mos_display_request_full();
    } else {
        web_show_error(mos_net_err_str(s_load_err));
    }
}

void mos_shell_web_load_url(const char* url) {
    web_navigate(url, -1);
}

static void web_navigate(const char* url, int target) {
    if (!s_page || (s_busy && !s_discard)) return;
    char norm[512];
    char input[512];
    if (url && url[0]) {
        snprintf(input, sizeof(input), "%s", url);
    } else if (s_url_ta) {
        const char* t = lv_textarea_get_text(s_url_ta);
        snprintf(input, sizeof(input), "%s", t ? t : "");
    } else {
        input[0] = '\0';
    }
    if (input[0] && !web_looks_like_address(input)) {
        char search[512];
        if (!web_search_url(input, search, sizeof(search))) {
            web_show_error("no search engine");
            return;
        }
        snprintf(input, sizeof(input), "%s", search);
    }
    mos_net_err_t err = mos_web_normalize_url(input, norm, sizeof(norm));
    if (err != MOS_NET_OK) {
        if (!s_page) return;
        web_show_error(err == MOS_NET_ERR_DENIED ? "address denied" : "invalid address");
        return;
    }
    if (s_discard) {
        snprintf(s_queued_url, sizeof(s_queued_url), "%s", norm);
        web_show_loading(norm);
        return;
    }
    s_target = target;
    mos_net_fetch_cancel_init(&s_cancel);
    snprintf(s_pending_url, sizeof(s_pending_url), "%s", norm);
    snprintf(s_worker_url, sizeof(s_worker_url), "%s", norm);
    s_busy = true;
    atomic_store_explicit(&s_completed, false, memory_order_relaxed);
    web_show_loading(norm);
    /* 32 KB: the site build (eBrowser tokenizer + cascade) runs after the
     * fetch on this stack. It is internal RAM, held only while loading. */
    if (!start_web_worker()) {
        s_load_err = MOS_NET_ERR_NO_MEM;
        atomic_store_explicit(&s_completed, true, memory_order_release);
    }
    mos_shell_web_poll();
}
