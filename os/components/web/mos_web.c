#include "mos_web.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void trim(const char* in, char* out, size_t cap) {
    if (cap == 0) return;
    size_t start = 0;
    size_t len = strlen(in);
    while (start < len && (in[start] == ' ' || in[start] == '\t' ||
                           in[start] == '\r' || in[start] == '\n')) {
        ++start;
    }
    while (len > start && (in[len - 1] == ' ' || in[len - 1] == '\t' ||
                           in[len - 1] == '\r' || in[len - 1] == '\n')) {
        --len;
    }
    size_t n = len - start;
    if (n + 1 > cap) n = cap - 1;
    memcpy(out, in + start, n);
    out[n] = '\0';
}

mos_net_err_t mos_web_normalize_url(const char* input, char* out, size_t cap) {
    if (input == NULL || out == NULL || cap == 0) return MOS_NET_ERR_ARG;
    char buf[1024];
    trim(input, buf, sizeof(buf));
    if (buf[0] == '\0') return MOS_NET_ERR_ARG;

    char candidate[1200];
    candidate[0] = '\0';
    int has_scheme = 0;
    for (size_t i = 0; buf[i] != '\0'; ++i) {
        if (buf[i] == ':') {
            if (i > 0) has_scheme = 1;
            break;
        }
        if (buf[i] == '/' || buf[i] == '?' || buf[i] == '#') break;
        if (!(isalnum((unsigned char)buf[i]) || buf[i] == '+' ||
              buf[i] == '-' || buf[i] == '.')) {
            break;
        }
    }

    if (has_scheme) {
        size_t i = 0;
        while (buf[i] != ':' && buf[i] != '\0') {
            if (buf[i] >= 'A' && buf[i] <= 'Z') buf[i] = (char)(buf[i] - 'A' + 'a');
            ++i;
        }
        snprintf(candidate, sizeof(candidate), "%s", buf);
    } else {
        if (buf[0] == '/' && buf[1] == '/') {
            snprintf(candidate, sizeof(candidate), "https:%s", buf);
        } else {
            snprintf(candidate, sizeof(candidate), "https://%s", buf);
        }
    }

    for (size_t i = 0; candidate[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)candidate[i];
        if (c < 0x20 || c == 0x7f || c == ' ') return MOS_NET_ERR_ARG;
    }

    if (strncmp(candidate, "http://", 7) != 0 && strncmp(candidate, "https://", 8) != 0) {
        return MOS_NET_ERR_DENIED;
    }

    char resolved[MOS_NET_FETCH_URL_MAX];
    resolved[0] = '\0';
    mos_net_err_t r = mos_net_fetch_resolve_link(candidate, "", resolved, sizeof(resolved));
    if (r != MOS_NET_OK) return r;
    if (resolved[0] == '\0') return MOS_NET_ERR_ARG;
    if (strlen(resolved) + 1 > cap) return MOS_NET_ERR_ARG;
    snprintf(out, cap, "%s", resolved);
    return MOS_NET_OK;
}

void mos_web_page_init(mos_web_page_t* page, char* text, uint32_t text_cap,
                       mos_web_html_block_t* blocks, uint32_t block_cap,
                       mos_web_html_link_t* links, uint32_t link_cap,
                       mos_web_html_span_t* spans, uint32_t span_cap) {
    if (page == NULL) return;
    memset(page, 0, sizeof(*page));
    page->text = text;
    page->text_cap = text_cap;
    page->blocks = blocks;
    page->block_cap = block_cap;
    page->links = links;
    page->link_cap = link_cap;
    page->spans = spans;
    page->span_cap = span_cap;
    mos_web_html_document_init(&page->doc, text, text_cap, blocks, block_cap, links, link_cap,
                               spans, span_cap);
}

typedef struct {
    char* buf;
    size_t len;
    size_t cap;
} body_sink_t;

static bool body_cb(const uint8_t* data, size_t len, size_t total, void* ctx) {
    body_sink_t* s = (body_sink_t*)ctx;
    if (s->buf == NULL) return true;
    if (s->len + len > s->cap) {
        size_t take = s->cap > s->len ? s->cap - s->len : 0;
        if (take > 0) {
            memcpy(s->buf + s->len, data, take);
            s->len += take;
        }
        return false;
    }
    memcpy(s->buf + s->len, data, len);
    s->len += len;
    (void)total;
    return true;
}

mos_net_err_t mos_web_load(mos_web_page_t* page, const char* url, uint32_t timeout_ms,
                           mos_net_fetch_cancel_t* cancel,
                           mos_web_fetch_fn fetch, void* fetch_ctx,
                           mos_web_html_resolver_fn resolver, void* resolver_ctx) {
    return mos_web_load_ex(page, url, timeout_ms, cancel, fetch, fetch_ctx, resolver,
                           resolver_ctx, NULL, NULL);
}

mos_net_err_t mos_web_load_ex(mos_web_page_t* page, const char* url, uint32_t timeout_ms,
                              mos_net_fetch_cancel_t* cancel,
                              mos_web_fetch_fn fetch, void* fetch_ctx,
                              mos_web_html_resolver_fn resolver, void* resolver_ctx,
                              mos_web_body_fn on_body, void* body_ctx) {
    if (page == NULL || url == NULL || fetch == NULL) return MOS_NET_ERR_ARG;

    mos_web_html_document_init(&page->doc, page->text, page->text_cap, page->blocks,
                               page->block_cap, page->links, page->link_cap, page->spans,
                               page->span_cap);
    page->text_len = 0;
    page->block_count = 0;
    page->link_count = 0;
    page->span_count = 0;
    page->loaded = false;
    page->url[0] = '\0';
    page->result = (mos_net_fetch_result_t){0};

    char norm[MOS_NET_FETCH_URL_MAX];
    mos_net_err_t nerr = mos_web_normalize_url(url, norm, sizeof(norm));
    if (nerr != MOS_NET_OK) return nerr;

    size_t cap = MOS_NET_FETCH_MAX_RESPONSE;
    char* body = (char*)malloc(cap);
    if (body == NULL) return MOS_NET_ERR_NO_MEM;

    body_sink_t sink;
    sink.buf = body;
    sink.len = 0;
    sink.cap = cap;

    mos_net_fetch_result_t res;
    memset(&res, 0, sizeof(res));
    mos_net_err_t err = fetch(fetch_ctx, norm, timeout_ms, cancel, body_cb, &sink, &res);

    page->result = res;
    if (res.final_url[0] != '\0') {
        snprintf(page->url, sizeof(page->url), "%s", res.final_url);
    } else {
        snprintf(page->url, sizeof(page->url), "%s", norm);
    }

    if (err == MOS_NET_OK || err == MOS_NET_ERR_TOO_LARGE) {
        mos_web_html_options_t opt;
        memset(&opt, 0, sizeof(opt));
        opt.base_url = page->url;
        opt.resolve_link = resolver;
        opt.resolver_ctx = resolver_ctx;
        mos_web_html_parser_t parser;
        memset(&parser, 0, sizeof(parser));
        if (mos_web_html_parser_init(&parser, &page->doc, &opt)) {
            mos_web_html_parser_feed(&parser, body, sink.len);
            mos_web_html_parser_finish(&parser);
            page->text_len = page->doc.text_len;
            page->block_count = page->doc.block_count;
            page->link_count = page->doc.link_count;
            page->span_count = page->doc.span_count;
            page->loaded = (page->doc.block_count > 0 || sink.len == 0);
        }
        if (on_body) on_body(body_ctx, page, body, sink.len);
    }

    free(body);
    return err;
}

void mos_web_clear_session(void) {
    mos_net_fetch_clear_cookies();
}

/* ---- M4b models ------------------------------------------------------- */

void mos_web_stack_init(mos_web_session_stack_t* s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
}

bool mos_web_stack_push(mos_web_session_stack_t* s, const char* url, int page_index) {
    if (!s || !url) return false;
    /* A fresh navigation after Back replaces the forward branch. */
    if (s->count > s->cursor + 1) s->count = s->cursor + 1;
    if (s->count < MOS_WEB_STACK_MAX) {
        s->entries[s->count].page_index = page_index;
        snprintf(s->entries[s->count].url, sizeof(s->entries[s->count].url), "%s", url);
        s->cursor = s->count;
        ++s->count;
    } else {
        /* evict oldest */
        memmove(&s->entries[0], &s->entries[1], sizeof(s->entries[0]) * (MOS_WEB_STACK_MAX - 1));
        s->entries[MOS_WEB_STACK_MAX - 1].page_index = page_index;
        snprintf(s->entries[MOS_WEB_STACK_MAX - 1].url, sizeof(s->entries[MOS_WEB_STACK_MAX - 1].url), "%s", url);
        s->cursor = MOS_WEB_STACK_MAX - 1;
    }
    return true;
}

bool mos_web_stack_back(mos_web_session_stack_t* s) {
    if (!s || s->cursor <= 0) return false;
    --s->cursor;
    return true;
}

bool mos_web_stack_forward(mos_web_session_stack_t* s) {
    if (!s || s->cursor + 1 >= s->count) return false;
    ++s->cursor;
    return true;
}

const mos_web_stack_entry_t* mos_web_stack_current(const mos_web_session_stack_t* s) {
    if (!s || s->count == 0) return NULL;
    if (s->cursor < 0 || s->cursor >= s->count) return NULL;
    return &s->entries[s->cursor];
}

int mos_web_stack_count(const mos_web_session_stack_t* s) {
    return s ? s->count : 0;
}

void mos_web_history_init(mos_web_history_t* h) {
    if (h) memset(h, 0, sizeof(*h));
}

static int find_url(const mos_web_history_item_t* items, int count, const char* url) {
    for (int i = 0; i < count; ++i) if (strcmp(items[i].url, url) == 0) return i;
    return -1;
}

bool mos_web_history_add(mos_web_history_t* h, const char* url, const char* title) {
    if (!h || !url || !url[0]) return false;
    int idx = find_url(h->items, h->count, url);
    if (idx >= 0) {
        /* move to front */
        mos_web_history_item_t tmp = h->items[idx];
        if (title && title[0]) snprintf(tmp.title, sizeof(tmp.title), "%s", title);
        memmove(&h->items[1], &h->items[0], sizeof(h->items[0]) * idx);
        h->items[0] = tmp;
        return true;
    }
    if (h->count >= MOS_WEB_HISTORY_MAX) {
        /* evict last */
        --h->count;
    }
    memmove(&h->items[1], &h->items[0], sizeof(h->items[0]) * h->count);
    snprintf(h->items[0].url, sizeof(h->items[0].url), "%s", url);
    snprintf(h->items[0].title, sizeof(h->items[0].title), "%s", (title && title[0]) ? title : url);
    ++h->count;
    return true;
}

bool mos_web_history_remove(mos_web_history_t* h, int index) {
    if (!h || index < 0 || index >= h->count) return false;
    memmove(&h->items[index], &h->items[index + 1], sizeof(h->items[0]) * (h->count - index - 1));
    --h->count;
    return true;
}

void mos_web_history_clear(mos_web_history_t* h) {
    if (h) memset(h, 0, sizeof(*h));
}

const mos_web_history_item_t* mos_web_history_get(const mos_web_history_t* h, int index) {
    if (!h || index < 0 || index >= h->count) return NULL;
    return &h->items[index];
}

int mos_web_history_count(const mos_web_history_t* h) {
    return h ? h->count : 0;
}

void mos_web_bookmarks_init(mos_web_bookmarks_t* b) {
    if (b) memset(b, 0, sizeof(*b));
}

bool mos_web_bookmarks_add(mos_web_bookmarks_t* b, const char* url, const char* title) {
    if (!b || !url || !url[0]) return false;
    if (find_url((const mos_web_history_item_t*)b->items, b->count, url) >= 0) return true; /* dedupe */
    if (b->count >= MOS_WEB_BOOKMARK_MAX) return false;
    snprintf(b->items[b->count].url, sizeof(b->items[b->count].url), "%s", url);
    snprintf(b->items[b->count].title, sizeof(b->items[b->count].title), "%s", (title && title[0]) ? title : url);
    ++b->count;
    return true;
}

bool mos_web_bookmarks_remove(mos_web_bookmarks_t* b, int index) {
    if (!b || index < 0 || index >= b->count) return false;
    memmove(&b->items[index], &b->items[index + 1], sizeof(b->items[0]) * (b->count - index - 1));
    --b->count;
    return true;
}

void mos_web_bookmarks_clear(mos_web_bookmarks_t* b) {
    if (b) memset(b, 0, sizeof(*b));
}

int mos_web_bookmarks_count(const mos_web_bookmarks_t* b) {
    return b ? b->count : 0;
}

const mos_web_history_item_t* mos_web_bookmarks_get(const mos_web_bookmarks_t* b, int index) {
    if (!b || index < 0 || index >= b->count) return NULL;
    return &b->items[index];
}

size_t mos_web_history_serialize(const mos_web_history_t* h, void* buf, size_t cap) {
    if (!h || !buf) return 0;
    /* format: uint32 count, then count records of two fixed char arrays */
    size_t need = sizeof(uint32_t) + (size_t)h->count * (MOS_NET_FETCH_URL_MAX + 128);
    if (need > cap) return 0;
    unsigned char* p = (unsigned char*)buf;
    uint32_t cnt = (uint32_t)h->count;
    memcpy(p, &cnt, sizeof(cnt));
    p += sizeof(cnt);
    for (int i = 0; i < h->count; ++i) {
        memcpy(p, h->items[i].url, MOS_NET_FETCH_URL_MAX);
        p += MOS_NET_FETCH_URL_MAX;
        memcpy(p, h->items[i].title, 128);
        p += 128;
    }
    return need;
}

int mos_web_history_deserialize(mos_web_history_t* h, const void* buf, size_t len) {
    if (!h || !buf) return 0;
    mos_web_history_init(h);
    if (len < sizeof(uint32_t)) return 0;
    const unsigned char* p = (const unsigned char*)buf;
    uint32_t cnt;
    memcpy(&cnt, p, sizeof(cnt));
    p += sizeof(cnt);
    if (cnt > MOS_WEB_HISTORY_MAX) cnt = MOS_WEB_HISTORY_MAX;
    size_t rec = MOS_NET_FETCH_URL_MAX + 128;
    if (len < sizeof(uint32_t) + cnt * rec) return 0;
    for (uint32_t i = 0; i < cnt; ++i) {
        memcpy(h->items[i].url, p, MOS_NET_FETCH_URL_MAX);
        p += MOS_NET_FETCH_URL_MAX;
        memcpy(h->items[i].title, p, 128);
        p += 128;
        h->items[i].url[MOS_NET_FETCH_URL_MAX - 1] = '\0';
        h->items[i].title[127] = '\0';
        ++h->count;
    }
    return h->count;
}

size_t mos_web_bookmarks_serialize(const mos_web_bookmarks_t* b, void* buf, size_t cap) {
    if (!b || !buf) return 0;
    size_t need = sizeof(uint32_t) + (size_t)b->count * (MOS_NET_FETCH_URL_MAX + 128);
    if (need > cap) return 0;
    unsigned char* p = (unsigned char*)buf;
    uint32_t cnt = (uint32_t)b->count;
    memcpy(p, &cnt, sizeof(cnt));
    p += sizeof(cnt);
    for (int i = 0; i < b->count; ++i) {
        memcpy(p, b->items[i].url, MOS_NET_FETCH_URL_MAX);
        p += MOS_NET_FETCH_URL_MAX;
        memcpy(p, b->items[i].title, 128);
        p += 128;
    }
    return need;
}

int mos_web_bookmarks_deserialize(mos_web_bookmarks_t* b, const void* buf, size_t len) {
    if (!b || !buf) return 0;
    mos_web_bookmarks_init(b);
    if (len < sizeof(uint32_t)) return 0;
    const unsigned char* p = (const unsigned char*)buf;
    uint32_t cnt;
    memcpy(&cnt, p, sizeof(cnt));
    p += sizeof(cnt);
    if (cnt > MOS_WEB_BOOKMARK_MAX) cnt = MOS_WEB_BOOKMARK_MAX;
    size_t rec = MOS_NET_FETCH_URL_MAX + 128;
    if (len < sizeof(uint32_t) + cnt * rec) return 0;
    for (uint32_t i = 0; i < cnt; ++i) {
        memcpy(b->items[i].url, p, MOS_NET_FETCH_URL_MAX);
        p += MOS_NET_FETCH_URL_MAX;
        memcpy(b->items[i].title, p, 128);
        p += 128;
        b->items[i].url[MOS_NET_FETCH_URL_MAX - 1] = '\0';
        b->items[i].title[127] = '\0';
        ++b->count;
    }
    return b->count;
}

int mos_web_block_segments(const mos_web_html_document_t* doc, uint32_t block,
                           mos_web_segment_t* out, int cap) {
    if (!doc || !out || cap <= 0) return 0;
    /* collect spans for this block in order */
    int n = 0;
    /* find block text length */
    uint32_t block_len = 0;
    for (uint32_t i = 0; i < doc->block_count; ++i) {
        if (i == block) { block_len = doc->blocks[i].text_length; break; }
    }
    /* iterate spans sorted by text_offset */
    /* simple: for each possible offset, but use spans array */
    /* Build segments: walk through spans in document order filtered by block */
    uint32_t pos = 0;
    /* gather spans for block */
    /* We'll iterate spans in document order */
    /* First, create a list of (offset,length,link) for this block */
    /* Use static small buffer */
    mos_web_html_span_t local[64];
    int lcount = 0;
    for (uint32_t i = 0; i < doc->span_count && lcount < 64; ++i) {
        if (doc->spans[i].block == block) local[lcount++] = doc->spans[i];
    }
    /* sort by text_offset (insertion sort) */
    for (int i = 1; i < lcount; ++i) {
        mos_web_html_span_t key = local[i];
        int j = i - 1;
        while (j >= 0 && local[j].text_offset > key.text_offset) { local[j+1] = local[j]; --j; }
        local[j+1] = key;
    }
    /* emit segments */
    pos = 0;
    for (int i = 0; i < lcount && n < cap; ++i) {
        if (local[i].text_offset > pos) {
            /* plain run */
            if (n < cap) {
                out[n].text_offset = pos;
                out[n].text_length = local[i].text_offset - pos;
                out[n].link = -1;
                out[n].openable = false;
                ++n;
            }
        }
        if (n < cap) {
            int lk = local[i].link;
            bool openable = false;
            if (lk >= 0 && lk < (int)doc->link_count) {
                openable = (doc->links[lk].status == MOS_WEB_HTML_LINK_OK);
            }
            out[n].text_offset = local[i].text_offset;
            out[n].text_length = local[i].text_length;
            out[n].link = lk;
            out[n].openable = openable;
            ++n;
        }
        uint32_t end = local[i].text_offset + local[i].text_length;
        if (end > pos) pos = end;
    }
    if (pos < block_len && n < cap) {
        out[n].text_offset = pos;
        out[n].text_length = block_len - pos;
        out[n].link = -1;
        out[n].openable = false;
        ++n;
    }
    return n;
}