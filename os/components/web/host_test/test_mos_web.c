#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mos_net.h"
#include "mos_net_cookie.h"
#include "mos_web.h"
#include "web_html_parser.h"

static int g_failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)
#define CHECK_STR(got, want) do { const char* g_=(got); const char* w_=(want); if (strcmp(g_,w_)!=0){printf("FAIL %s:%d: got \"%s\" want \"%s\"\n",__FILE__,__LINE__,g_,w_);++g_failures;} } while(0)

static int g_clear_calls = 0;
void mos_net_fetch_clear_cookies(void) { ++g_clear_calls; }

static char g_text[64 * 1024];
static mos_web_html_block_t g_blocks[256];
static mos_web_html_link_t g_links[64];
static mos_web_html_span_t g_spans[512];

static void reset_storage(void) {
    memset(g_text, 0, sizeof(g_text));
    memset(g_blocks, 0, sizeof(g_blocks));
    memset(g_links, 0, sizeof(g_links));
    memset(g_spans, 0, sizeof(g_spans));
}

#define FAKE_MAX_RESPONSES 16
typedef struct { int status; const char* content_type; const char* body; size_t body_len;
                 mos_net_err_t error; bool error_only; bool truncated; } fake_response_t;
typedef struct { fake_response_t responses[FAKE_MAX_RESPONSES]; int response_count; int call_count; } fake_state_t;

static void fake_add(fake_state_t* s, fake_response_t r) {
    if (s->response_count < FAKE_MAX_RESPONSES) s->responses[s->response_count++]=r;
}

static mos_net_content_t classify(const char* ct) {
    if (ct == NULL || ct[0] == '\0') return MOS_NET_CONTENT_NONE;
    if (strcmp(ct, "text/html") == 0) return MOS_NET_CONTENT_HTML;
    if (strcmp(ct, "text/plain") == 0) return MOS_NET_CONTENT_TEXT;
    return MOS_NET_CONTENT_UNSUPPORTED;
}

static mos_net_err_t fake_fetch(void* ctx, const char* url, uint32_t timeout_ms,
    mos_net_fetch_cancel_t* cancel, mos_net_fetch_data_cb_t cb, void* cb_ctx,
    mos_net_fetch_result_t* out) {
    (void)timeout_ms;
    (void)cb;
    (void)cb_ctx;
    fake_state_t* s = (fake_state_t*)ctx;
    memset(out, 0, sizeof(*out));
    if (cancel && cancel->cancelled) {
        snprintf(out->final_url, sizeof(out->final_url), "%s", url);
        out->error = MOS_NET_ERR_CANCELLED;
        return MOS_NET_ERR_CANCELLED;
    }
    int idx = s->call_count++;
    if (idx >= s->response_count) return MOS_NET_ERR_IO;
    fake_response_t* r = &s->responses[idx];
    if (r->error_only) {
        out->error = r->error;
        snprintf(out->final_url, sizeof(out->final_url), "%s", url);
        return r->error;
    }
    out->status = r->status;
    snprintf(out->final_url, sizeof(out->final_url), "%s", url);
    if (r->content_type) {
        snprintf(out->content_type, sizeof(out->content_type), "%s", r->content_type);
        out->content = classify(r->content_type);
    }
    if (r->status == 401 || r->status == 403) {
        out->error = MOS_NET_ERR_AUTH;
        return MOS_NET_ERR_AUTH;
    }
    if (r->status < 200 || r->status > 299) {
        out->error = MOS_NET_ERR_HTTP;
        return MOS_NET_ERR_HTTP;
    }
    if (r->content_type == NULL || classify(r->content_type) == MOS_NET_CONTENT_UNSUPPORTED) {
        out->error = MOS_NET_ERR_UNSUPPORTED_CONTENT;
        return MOS_NET_ERR_UNSUPPORTED_CONTENT;
    }
    size_t to_send = r->body_len;
    bool truncated = r->truncated;
    if (to_send > MOS_NET_FETCH_MAX_RESPONSE) { to_send = MOS_NET_FETCH_MAX_RESPONSE; truncated = true; }
    size_t off = 0;
    size_t chunk = to_send < 512 ? (to_send == 0 ? 1 : to_send) : 512;
    if (to_send == 0) chunk = 0;
    while (off < to_send) {
        size_t take = to_send - off;
        if (chunk > 0 && take > chunk) take = chunk;
        if (take == 0) break;
        const uint8_t* data = (const uint8_t*)r->body + off;
        if (cb) {
            if (cancel && cancel->cancelled) {
                out->rx_bytes = off;
                out->error = MOS_NET_ERR_CANCELLED;
                out->truncated = truncated;
                return MOS_NET_ERR_CANCELLED;
            }
            if (!cb(data, take, off + take, cb_ctx)) {
                out->rx_bytes = off + take;
                out->error = (cancel && cancel->cancelled) ? MOS_NET_ERR_CANCELLED : MOS_NET_ERR_ABORTED;
                out->truncated = truncated;
                return out->error;
            }
        }
        off += take;
        if (cancel && cancel->cancelled) {
            out->rx_bytes = off;
            out->error = MOS_NET_ERR_CANCELLED;
            out->truncated = truncated;
            return MOS_NET_ERR_CANCELLED;
        }
    }
    out->rx_bytes = off;
    out->truncated = truncated;
    out->error = MOS_NET_OK;
    if (truncated) out->error = MOS_NET_ERR_TOO_LARGE;
    return out->error;
}

static mos_web_html_link_status_t resolve_for_web(void* ctx, const char* base, const char* href, char* out, size_t cap) {
    (void)ctx;
    mos_net_err_t err = mos_net_fetch_resolve_link(base, href, out, cap);
    if (err == MOS_NET_OK) return MOS_WEB_HTML_LINK_OK;
    if (err == MOS_NET_ERR_DENIED) return MOS_WEB_HTML_LINK_DENIED;
    return MOS_WEB_HTML_LINK_INVALID;
}

static void test_url_normalize(void) {
    char out[256];
    CHECK(mos_web_normalize_url("", out, sizeof(out)) == MOS_NET_ERR_ARG);
    CHECK(mos_web_normalize_url("   ", out, sizeof(out)) == MOS_NET_ERR_ARG);
    CHECK(mos_web_normalize_url("example.com", out, sizeof(out)) == MOS_NET_OK);
    CHECK_STR(out, "https://example.com/");
    CHECK(mos_web_normalize_url("http://192.168.1.5/x", out, sizeof(out)) == MOS_NET_OK);
    CHECK_STR(out, "http://192.168.1.5/x");
    CHECK(mos_web_normalize_url("ftp://example.com/x", out, sizeof(out)) == MOS_NET_ERR_DENIED);
    CHECK(mos_web_normalize_url("javascript:alert(1)", out, sizeof(out)) == MOS_NET_ERR_DENIED);
    CHECK(mos_web_normalize_url("http://example.com/x", out, sizeof(out)) == MOS_NET_ERR_DENIED);
}

static void test_fetch_mapping(void) {
    reset_storage();
    fake_state_t fake; memset(&fake,0,sizeof(fake));
    fake_response_t r = { .status=200, .content_type="text/html", .body="<p>Hello <a href=\"/x\">link</a></p>", .body_len=strlen("<p>Hello <a href=\"/x\">link</a></p>"), .error=0 };
    fake_add(&fake, r);
    mos_web_page_t page;
    mos_web_page_init(&page, g_text, sizeof(g_text), g_blocks, 256, g_links, 64, g_spans, 512);
    mos_net_fetch_cancel_t cancel; mos_net_fetch_cancel_init(&cancel);
    mos_net_err_t err = mos_web_load(&page, "https://example.com/page", 5000, &cancel, fake_fetch, &fake, resolve_for_web, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(page.loaded);
    CHECK(page.result.status == 200);
    CHECK(page.block_count >= 1);
    CHECK(page.link_count == 1);
    CHECK_STR(page.links[0].url, "https://example.com/x");
}

static void test_fetch_error(void) {
    reset_storage();
    fake_state_t fake; memset(&fake,0,sizeof(fake));
    fake_response_t r = { .status=200, .content_type="application/json", .body="{}", .body_len=2, .error=0 };
    fake_add(&fake, r);
    mos_web_page_t page;
    mos_web_page_init(&page, g_text, sizeof(g_text), g_blocks, 256, g_links, 64, g_spans, 512);
    mos_net_fetch_cancel_t cancel; mos_net_fetch_cancel_init(&cancel);
    mos_net_err_t err = mos_web_load(&page, "https://example.com/", 5000, &cancel, fake_fetch, &fake, resolve_for_web, NULL);
    CHECK(err == MOS_NET_ERR_UNSUPPORTED_CONTENT);
    CHECK(!page.loaded);
    CHECK(page.block_count == 0);
}

static void test_truncation(void) {
    reset_storage();
    char big[70000];
    memset(big, 'A', sizeof(big)-1);
    big[sizeof(big)-1] = '\0';
    fake_state_t fake; memset(&fake,0,sizeof(fake));
    fake_response_t r = { .status=200, .content_type="text/plain", .body=big, .body_len=strlen(big), .error=0 };
    fake_add(&fake, r);
    mos_web_page_t page;
    static char small_text[1024];
    static mos_web_html_block_t small_blocks[8];
    static mos_web_html_link_t small_links[4];
    static mos_web_html_span_t small_spans[8];
    mos_web_page_init(&page, small_text, sizeof(small_text), small_blocks, 8, small_links, 4, small_spans, 8);
    mos_net_fetch_cancel_t cancel; mos_net_fetch_cancel_init(&cancel);
    mos_net_err_t err = mos_web_load(&page, "https://example.com/big", 5000, &cancel, fake_fetch, &fake, resolve_for_web, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(page.doc.flags & MOS_WEB_HTML_DOC_TRUNCATED_OUTPUT);
}

static void test_link_hit(void) {
    reset_storage();
    const char* html = "<p>See <a href=\"https://example.com/y\">here</a> now</p>";
    fake_state_t fake; memset(&fake,0,sizeof(fake));
    fake_response_t r = { .status=200, .content_type="text/html", .body=(char*)html, .body_len=strlen(html), .error=0 };
    fake_add(&fake, r);
    mos_web_page_t page;
    mos_web_page_init(&page, g_text, sizeof(g_text), g_blocks, 256, g_links, 64, g_spans, 512);
    mos_net_fetch_cancel_t cancel; mos_net_fetch_cancel_init(&cancel);
    mos_web_load(&page, "https://example.com/", 5000, &cancel, fake_fetch, &fake, resolve_for_web, NULL);
    CHECK(page.link_count == 1);
    char* pos = strstr(page.text, "here");
    CHECK(pos != NULL);
    uint32_t off = (uint32_t)(pos - page.text);
    int li = mos_web_html_link_at(&page.doc, 0, off);
    CHECK(li == 0);
}

static void test_cancel(void) {
    reset_storage();
    fake_state_t fake; memset(&fake,0,sizeof(fake));
    fake_response_t r = { .status=200, .content_type="text/html", .body="<p>x</p>", .body_len=8, .error=0 };
    fake_add(&fake, r);
    mos_web_page_t page;
    mos_web_page_init(&page, g_text, sizeof(g_text), g_blocks, 256, g_links, 64, g_spans, 512);
    mos_net_fetch_cancel_t cancel; mos_net_fetch_cancel_init(&cancel);
    mos_net_fetch_cancel(&cancel);
    mos_net_err_t err = mos_web_load(&page, "https://example.com/", 5000, &cancel, fake_fetch, &fake, resolve_for_web, NULL);
    CHECK(err == MOS_NET_ERR_CANCELLED);
    CHECK(fake.call_count == 0);
}

static void test_cookie_clear(void) {
    g_clear_calls = 0;
    mos_web_clear_session();
    CHECK(g_clear_calls == 1);
}

static void test_bounds(void) {
    mos_web_page_t page;
    mos_web_page_init(&page, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    CHECK(page.text_cap == 0);
    mos_web_html_document_t doc;
    mos_web_html_document_init(&doc, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    mos_web_html_parser_t parser;
    memset(&parser,0,sizeof(parser));
    mos_web_html_options_t opt = { .base_url = "https://example.com/", .resolve_link = NULL, .resolver_ctx = NULL };
    CHECK(mos_web_html_parser_init(&parser, &doc, &opt) == true);
    mos_web_html_parser_feed(&parser, "<p>hi</p>", 9);
    mos_web_html_parser_finish(&parser);
    CHECK(doc.block_count == 0);
}

static void test_stack(void) {
    mos_web_session_stack_t s;
    mos_web_stack_init(&s);
    CHECK(mos_web_stack_count(&s) == 0);
    CHECK(mos_web_stack_push(&s, "https://a/", 0));
    CHECK(mos_web_stack_push(&s, "https://b/", 1));
    CHECK(mos_web_stack_count(&s) == 2);
    const mos_web_stack_entry_t* cur = mos_web_stack_current(&s);
    CHECK(cur && strcmp(cur->url, "https://b/") == 0);
    CHECK(mos_web_stack_back(&s));
    cur = mos_web_stack_current(&s);
    CHECK(cur && strcmp(cur->url, "https://a/") == 0);
    CHECK(!mos_web_stack_back(&s)); /* at bottom */
    CHECK(mos_web_stack_forward(&s));
    cur = mos_web_stack_current(&s);
    CHECK(cur && strcmp(cur->url, "https://b/") == 0);
    CHECK(mos_web_stack_back(&s));
    CHECK(mos_web_stack_push(&s, "https://c/", 0));
    CHECK(s.count == 2 && !mos_web_stack_forward(&s));
    CHECK(mos_web_stack_back(&s) && strcmp(mos_web_stack_current(&s)->url, "https://a/") == 0);
    /* bounds: push beyond max */
    mos_web_session_stack_t s2; mos_web_stack_init(&s2);
    for (int i = 0; i < MOS_WEB_STACK_MAX + 3; ++i) {
        char u[64]; snprintf(u, sizeof(u), "https://x/%d", i);
        mos_web_stack_push(&s2, u, i);
    }
    CHECK(mos_web_stack_count(&s2) == MOS_WEB_STACK_MAX);
}

static void test_history(void) {
    mos_web_history_t h;
    mos_web_history_init(&h);
    CHECK(mos_web_history_add(&h, "https://a/", "A"));
    CHECK(mos_web_history_add(&h, "https://b/", "B"));
    CHECK(mos_web_history_count(&h) == 2);
    /* dedupe */
    CHECK(mos_web_history_add(&h, "https://a/", "A2"));
    CHECK(mos_web_history_count(&h) == 2);
    const mos_web_history_item_t* it = mos_web_history_get(&h, 0);
    CHECK(it && strcmp(it->url, "https://a/") == 0 && strcmp(it->title, "A2") == 0);
    /* remove + clear */
    CHECK(mos_web_history_remove(&h, 0));
    CHECK(mos_web_history_count(&h) == 1);
    mos_web_history_clear(&h);
    CHECK(mos_web_history_count(&h) == 0);
    /* eviction */
    mos_web_history_t h2; mos_web_history_init(&h2);
    for (int i = 0; i < MOS_WEB_HISTORY_MAX + 2; ++i) {
        char u[64]; snprintf(u, sizeof(u), "https://h/%d", i);
        mos_web_history_add(&h2, u, u);
    }
    CHECK(mos_web_history_count(&h2) == MOS_WEB_HISTORY_MAX);
}

static void test_bookmarks(void) {
    mos_web_bookmarks_t b;
    mos_web_bookmarks_init(&b);
    CHECK(mos_web_bookmarks_add(&b, "https://a/", "A"));
    CHECK(mos_web_bookmarks_add(&b, "https://a/", "A")); /* dedupe */
    CHECK(mos_web_bookmarks_count(&b) == 1);
    CHECK(mos_web_bookmarks_remove(&b, 0));
    CHECK(mos_web_bookmarks_count(&b) == 0);
    CHECK(!mos_web_bookmarks_remove(&b, 0));
}

static void test_persist(void) {
    mos_web_history_t h; mos_web_history_init(&h);
    mos_web_history_add(&h, "https://a/", "A");
    mos_web_history_add(&h, "https://b/", "B");
    char buf[65536];
    size_t n = mos_web_history_serialize(&h, buf, sizeof(buf));
    CHECK(n > 0);
    mos_web_history_t h2; mos_web_history_init(&h2);
    int c = mos_web_history_deserialize(&h2, buf, n);
    CHECK(c == 2);
    CHECK(mos_web_history_count(&h2) == 2);
    const mos_web_history_item_t* it = mos_web_history_get(&h2, 0);
    CHECK(it && strcmp(it->url, "https://b/") == 0);
}

static void test_segments(void) {
    /* build a tiny doc with one link span */
    static char text[256];
    strcpy(text, "Hello link end");
    mos_web_html_block_t blocks[4]; memset(blocks, 0, sizeof(blocks));
    blocks[0].text_offset = 0; blocks[0].text_length = strlen(text);
    mos_web_html_link_t links[4]; memset(links, 0, sizeof(links));
    links[0].status = MOS_WEB_HTML_LINK_OK;
    mos_web_html_span_t spans[4]; memset(spans, 0, sizeof(spans));
    spans[0].block = 0; spans[0].text_offset = 6; spans[0].text_length = 4; spans[0].link = 0;
    mos_web_html_document_t doc;
    mos_web_html_document_init(&doc, text, sizeof(text), blocks, 4, links, 4, spans, 4);
    doc.block_count = 1; doc.link_count = 1; doc.span_count = 1;
    mos_web_segment_t segs[8];
    int n = mos_web_block_segments(&doc, 0, segs, 8);
    CHECK(n >= 2);
    /* first segment plain before link */
    CHECK(segs[0].link == -1);
    /* link segment openable */
    int found = 0;
    for (int i = 0; i < n; ++i) if (segs[i].link == 0) { CHECK(segs[i].openable); found = 1; }
    CHECK(found);
    /* denied link not openable */
    links[0].status = MOS_WEB_HTML_LINK_DENIED;
    int n2 = mos_web_block_segments(&doc, 0, segs, 8);
    CHECK(n2 >= 2);
    for (int i = 0; i < n2; ++i) if (segs[i].link == 0) CHECK(!segs[i].openable);
}

int main(void) {
    test_url_normalize();
    test_fetch_mapping();
    test_fetch_error();
    test_truncation();
    test_link_hit();
    test_cancel();
    test_cookie_clear();
    test_bounds();
    test_stack();
    test_history();
    test_bookmarks();
    test_persist();
    test_segments();
    if (g_failures) {
        printf("web host tests: FAILED (%d)\n", g_failures);
        return 1;
    }
    printf("web host tests: OK\n");
    return 0;
}