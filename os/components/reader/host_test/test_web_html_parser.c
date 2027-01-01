/* Host tests for the link-aware Web HTML parser/model (P2-11b).
 *
 * Build/run: bash os/components/reader/host_test/run.sh
 * The parser itself is pure C; the URL cases call the real shared
 * mos_net_fetch_resolve_link() from services/net (host-testable modules).
 */
#include <stdio.h>
#include <string.h>

#include "web_html_parser.h"
#include "mos_net.h"

static int g_failures;
static int g_resolve_calls;

static char g_text[MOS_WEB_HTML_TEXT_MAX];
static mos_web_html_block_t g_blocks[MOS_WEB_HTML_BLOCKS_MAX];
static mos_web_html_link_t g_links[MOS_WEB_HTML_LINKS_MAX];
static mos_web_html_span_t g_spans[MOS_WEB_HTML_SPANS_MAX];
static mos_web_html_parser_t g_parser;
static mos_web_html_document_t g_doc;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

static void Failf(const char* what, unsigned line, const char* got, const char* want) {
    printf("FAIL %s:%u: got \"%s\" want \"%s\"\n", what, line, got ? got : "(null)",
           want ? want : "(null)");
    ++g_failures;
}

static void DocReset(void) {
    g_resolve_calls = 0;
    memset(&g_doc, 0, sizeof(g_doc));
    mos_web_html_document_init(&g_doc, g_text, (uint32_t)sizeof(g_text), g_blocks,
                               (uint32_t)(sizeof(g_blocks) / sizeof(g_blocks[0])), g_links,
                               (uint32_t)(sizeof(g_links) / sizeof(g_links[0])), g_spans,
                               (uint32_t)(sizeof(g_spans) / sizeof(g_spans[0])));
}

/* Deterministic fake resolver for parser-centric cases. It never mirrors the
 * shared URL policy; URL tests use SharedResolve below. */
static mos_web_html_link_status_t FakeResolve(void* ctx, const char* base, const char* href,
                                              char* out, size_t cap) {
    (void)ctx;
    (void)base;
    ++g_resolve_calls;
    if (strncmp(href, "javascript:", 11) == 0 || strncmp(href, "data:", 5) == 0 ||
        strncmp(href, "mailto:", 7) == 0) {
        return MOS_WEB_HTML_LINK_DENIED;
    }
    if (strncmp(href, "invalid:", 8) == 0) return MOS_WEB_HTML_LINK_INVALID;
    if (strncmp(href, "long:", 5) == 0) return MOS_WEB_HTML_LINK_TOO_LONG;
    int n;
    if (strncmp(href, "http://", 7) == 0 || strncmp(href, "https://", 8) == 0) {
        n = snprintf(out, cap, "%s", href);
    } else if (href[0] == '/') {
        n = snprintf(out, cap, "https://fake.test%s", href);
    } else {
        n = snprintf(out, cap, "https://fake.test/base/%s", href);
    }
    if (n < 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return MOS_WEB_HTML_LINK_TOO_LONG;
    }
    return MOS_WEB_HTML_LINK_OK;
}

static mos_web_html_link_status_t SharedResolve(void* ctx, const char* base, const char* href,
                                                char* out, size_t cap) {
    (void)ctx;
    const mos_net_err_t err = mos_net_fetch_resolve_link(base, href, out, cap);
    if (err == MOS_NET_OK) return MOS_WEB_HTML_LINK_OK;
    if (err == MOS_NET_ERR_DENIED) return MOS_WEB_HTML_LINK_DENIED;
    return MOS_WEB_HTML_LINK_INVALID;
}

static mos_web_html_link_status_t BadOkResolve(void* ctx, const char* base, const char* href,
                                               char* out, size_t cap) {
    (void)ctx;
    (void)base;
    (void)href;
    snprintf(out, cap, "ftp://not-http/");
    return MOS_WEB_HTML_LINK_OK;
}

static void ParseEx(const char* html, size_t len, mos_web_html_resolver_fn resolver,
                    const char* base) {
    DocReset();
    mos_web_html_options_t opt;
    memset(&opt, 0, sizeof(opt));
    opt.base_url = base;
    opt.resolve_link = resolver;
    CHECK(mos_web_html_parser_init(&g_parser, &g_doc, &opt));
    mos_web_html_parser_feed(&g_parser, html, len);
    mos_web_html_parser_finish(&g_parser);
}

#define PARSE(html) ParseEx((html), strlen(html), FakeResolve, "https://fake.test/")
#define PARSE_SHARED(html, base) ParseEx((html), strlen(html), SharedResolve, (base))

static const char* BlockText(uint32_t i) { return g_text + g_doc.blocks[i].text_offset; }

static void CheckBlock(uint32_t i, const char* want) {
    if (i >= g_doc.block_count) {
        printf("FAIL block %u missing (count %u)\n", (unsigned)i, (unsigned)g_doc.block_count);
        ++g_failures;
        return;
    }
    const uint32_t len = g_doc.blocks[i].text_length;
    if (len != strlen(want) || memcmp(BlockText(i), want, len) != 0) {
        char got[256];
        const size_t n = len < sizeof(got) - 1 ? len : sizeof(got) - 1;
        memcpy(got, BlockText(i), n);
        got[n] = '\0';
        Failf("block", (unsigned)__LINE__, got, want);
    }
}

static void CheckLink(uint32_t i, mos_web_html_link_status_t st, const char* url) {
    if (i >= g_doc.link_count) {
        printf("FAIL link %u missing (count %u)\n", (unsigned)i, (unsigned)g_doc.link_count);
        ++g_failures;
        return;
    }
    const mos_web_html_link_t* l = &g_doc.links[i];
    if (l->status != (uint8_t)st) {
        printf("FAIL link %u status: got %u want %u\n", (unsigned)i, (unsigned)l->status,
               (unsigned)st);
        ++g_failures;
    }
    if (strcmp(l->url, url) != 0) Failf("link url", (unsigned)__LINE__, l->url, url);
}

static void CheckSpan(uint32_t i, uint32_t link, uint32_t block, uint32_t off, uint32_t len) {
    if (i >= g_doc.span_count) {
        printf("FAIL span %u missing (count %u)\n", (unsigned)i, (unsigned)g_doc.span_count);
        ++g_failures;
        return;
    }
    const mos_web_html_span_t* s = &g_doc.spans[i];
    if (s->link != link || s->block != block || s->text_offset != off || s->text_length != len) {
        printf("FAIL span %u: got link=%u block=%u off=%u len=%u want link=%u block=%u off=%u len=%u\n",
               (unsigned)i, (unsigned)s->link, (unsigned)s->block, (unsigned)s->text_offset,
               (unsigned)s->text_length, (unsigned)link, (unsigned)block, (unsigned)off,
               (unsigned)len);
        ++g_failures;
    }
}

/* ------------------------------------------------------------------------- */

static void test_text_and_link_spans(void) {
    PARSE("<h1>Hello &amp; welcome</h1><p>Read <a href=\"/docs/page#top\">the <b>docs</b></a> now.</p>"
          "<p>Bye</p>");
    CHECK(g_doc.block_count == 3);
    CHECK(g_doc.blocks[0].heading_level == 1);
    CheckBlock(0, "Hello & welcome");
    CHECK(g_doc.blocks[1].heading_level == 0);
    CheckBlock(1, "Read the docs now.");
    CheckBlock(2, "Bye");
    CHECK(g_doc.link_count == 1);
    CheckLink(0, MOS_WEB_HTML_LINK_OK, "https://fake.test/docs/page");
    CHECK(g_doc.span_count == 1);
    CheckSpan(0, 0, 1, 5, 8);
    CHECK(mos_web_html_link_at(&g_doc, 1, 4) == -1);
    CHECK(mos_web_html_link_at(&g_doc, 1, 5) == 0);
    CHECK(mos_web_html_link_at(&g_doc, 1, 12) == 0);
    CHECK(mos_web_html_link_at(&g_doc, 1, 13) == -1);
    CHECK(mos_web_html_link_at(&g_doc, 0, 0) == -1);
    CHECK(g_resolve_calls == 1);
}

static void test_adjacent_and_nested_links(void) {
    PARSE("<p><a href=\"/a\">one</a><a href=\"/b\">two</a> <a href=\"/c\">three</a></p>");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "onetwo three");
    CHECK(g_doc.link_count == 3);
    CheckLink(0, MOS_WEB_HTML_LINK_OK, "https://fake.test/a");
    CheckLink(1, MOS_WEB_HTML_LINK_OK, "https://fake.test/b");
    CheckLink(2, MOS_WEB_HTML_LINK_OK, "https://fake.test/c");
    CHECK(g_doc.span_count == 3);
    CheckSpan(0, 0, 0, 0, 3);
    CheckSpan(1, 1, 0, 3, 3);
    CheckSpan(2, 2, 0, 7, 5);
    CHECK(mos_web_html_link_at(&g_doc, 0, 0) == 0);
    CHECK(mos_web_html_link_at(&g_doc, 0, 2) == 0);
    CHECK(mos_web_html_link_at(&g_doc, 0, 3) == 1);
    CHECK(mos_web_html_link_at(&g_doc, 0, 5) == 1);
    CHECK(mos_web_html_link_at(&g_doc, 0, 6) == -1);
    CHECK(mos_web_html_link_at(&g_doc, 0, 7) == 2);
    CHECK(mos_web_html_link_at(&g_doc, 0, 11) == 2);
    CHECK(mos_web_html_link_at(&g_doc, 0, 12) == -1);

    /* Malformed nested anchor: the new <a> closes the old one; no overlap. */
    PARSE("<p><a href=\"/outer\">out<a href=\"/inner\">in</a>er</a></p>");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "outiner");
    CHECK(g_doc.link_count == 2);
    CheckLink(0, MOS_WEB_HTML_LINK_OK, "https://fake.test/outer");
    CheckLink(1, MOS_WEB_HTML_LINK_OK, "https://fake.test/inner");
    CHECK(g_doc.span_count == 2);
    CheckSpan(0, 0, 0, 0, 3);
    CheckSpan(1, 1, 0, 3, 2);
    CHECK(mos_web_html_link_at(&g_doc, 0, 2) == 0);
    CHECK(mos_web_html_link_at(&g_doc, 0, 3) == 1);
    CHECK(mos_web_html_link_at(&g_doc, 0, 4) == 1);
    CHECK(mos_web_html_link_at(&g_doc, 0, 5) == -1);

    /* Unclosed anchor at EOF still finalizes its text and target. */
    PARSE("<p>go <a href=\"/u\">now");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "go now");
    CHECK(g_doc.link_count == 1);
    CheckLink(0, MOS_WEB_HTML_LINK_OK, "https://fake.test/u");
    CheckSpan(0, 0, 0, 3, 3);

    /* A link may span a paragraph break; each block gets its own span. */
    PARSE("<p><a href=\"/span\">start</p><p>more</a> end</p>");
    CHECK(g_doc.block_count == 2);
    CheckBlock(0, "start");
    CheckBlock(1, "more end");
    CHECK(g_doc.link_count == 1);
    CheckLink(0, MOS_WEB_HTML_LINK_OK, "https://fake.test/span");
    CHECK(g_doc.span_count == 2);
    CheckSpan(0, 0, 0, 0, 5);
    CheckSpan(1, 0, 1, 0, 4);
    CHECK(g_doc.links[0].first_span == 0 && g_doc.links[0].span_count == 2);
    CHECK(mos_web_html_link_at(&g_doc, 0, 0) == 0);
    CHECK(mos_web_html_link_at(&g_doc, 0, 4) == 0);
    CHECK(mos_web_html_link_at(&g_doc, 1, 0) == 0);
    CHECK(mos_web_html_link_at(&g_doc, 1, 3) == 0);
    CHECK(mos_web_html_link_at(&g_doc, 1, 4) == -1);

    /* Empty anchors contribute no link entry but are still resolved. */
    PARSE("<p><a href=\"/x\"></a>text <a href=\"/y\"><b></b></a></p>");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "text");
    CHECK(g_doc.link_count == 0);
    CHECK(g_doc.span_count == 0);
    CHECK(g_resolve_calls == 2);
}

static void test_whitespace_reader_rules(void) {
    /* Same collapse rules as the stock Reader parser: CR dropped, LF/TAB ->
     * space, runs collapsed, &nbsp; a space, no leading/trailing spaces. */
    PARSE("<p>A\r\n\t  B&nbsp;&nbsp;C</p><p> D\tE </p>");
    CHECK(g_doc.block_count == 2);
    CheckBlock(0, "A B C");
    CheckBlock(1, "D E");
    /* br keeps a newline inside the current block. */
    PARSE("<p>one<br>two<br><br>three</p>");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "one\ntwo\nthree");
}

static void test_entities_cdata_comments(void) {
    PARSE("<p>A &amp; B &lt; C &#x1F600; &bogus; &nbsp; end</p>"
          "<p><![CDATA[ x < y & z ]]></p><!-- hidden <a href=\"/x\">no</a> -->"
          "<p>after</p><p>&#xD800; &#0;</p>");
    CHECK(g_doc.block_count == 4);
    CheckBlock(0, "A & B < C \xF0\x9F\x98\x80 &bogus; end");
    CheckBlock(1, "x < y & z");
    CheckBlock(2, "after");
    CheckBlock(3, "? ?");
    CHECK(g_doc.link_count == 0);
    CHECK(g_doc.span_count == 0);
    CHECK(g_resolve_calls == 0);
}

static void test_headings_lists_quote_pre(void) {
    PARSE("<h2>Title</h2><ul><li>one</li><li>two</li></ul><ol><li>first</li></ol>"
          "<blockquote><p>quoted</p></blockquote><pre>line1\n  line2</pre><h3>Sub</h3>");
    CHECK(g_doc.block_count == 7);
    CHECK(g_doc.blocks[0].heading_level == 2);
    CHECK(g_doc.blocks[0].flags == 0);
    CheckBlock(0, "Title");
    CHECK(g_doc.blocks[1].flags == MOS_WEB_HTML_BLOCK_LIST_ITEM);
    CHECK(g_doc.blocks[1].list_depth == 1);
    CheckBlock(1, "one");
    CHECK(g_doc.blocks[2].flags == MOS_WEB_HTML_BLOCK_LIST_ITEM);
    CheckBlock(2, "two");
    CHECK(g_doc.blocks[3].flags ==
          (MOS_WEB_HTML_BLOCK_LIST_ITEM | MOS_WEB_HTML_BLOCK_LIST_ORDERED));
    CHECK(g_doc.blocks[3].list_depth == 1);
    CheckBlock(3, "first");
    CHECK(g_doc.blocks[4].flags == MOS_WEB_HTML_BLOCK_QUOTE);
    CheckBlock(4, "quoted");
    CHECK(g_doc.blocks[5].flags == MOS_WEB_HTML_BLOCK_PRE);
    CheckBlock(5, "line1\n  line2");
    CHECK(g_doc.blocks[6].heading_level == 3);
    CheckBlock(6, "Sub");
}

static void test_images_alt_only(void) {
    PARSE("<p>Before <img src=\"/img/x.png\" alt=\"A photo &amp; caption\"> after.</p>"
          "<p><a href=\"/go\"><img src=\"/img/y.png\" alt=\"  Icon  \"></a></p>"
          "<p><img src=\"/img/z.png\"></p>");
    CHECK(g_doc.block_count == 2);
    CheckBlock(0, "Before A photo & caption after.");
    CheckBlock(1, "Icon");
    CHECK(g_doc.link_count == 1);
    CheckLink(0, MOS_WEB_HTML_LINK_OK, "https://fake.test/go");
    CHECK(g_doc.span_count == 1);
    CheckSpan(0, 0, 1, 0, 4);
    CHECK(g_resolve_calls == 1); /* only the anchor; img src is never resolved */
}

static void test_scripts_styles_forms_excluded(void) {
    PARSE("<html><head><title>Hidden</title><style>.x{color:red}</style>"
          "<script>var s=\"<p>no</p><a href='/bad'>no</a>\";</script></head>"
          "<body><p>Visible</p>"
          "<script>if (a < b) { document.write('<p>nope</p>'); }</script>"
          "<style>p{}</style>"
          "<form><label>Name</label><input value=\"v\"><button>Go</button>"
          "<select><option>Opt</option></select></form>"
          "<noscript>Fallback</noscript><svg><text>vec</text></svg>"
          "<template><p>tpl</p></template><p>End</p></body></html>");
    CHECK(g_doc.block_count == 3);
    CheckBlock(0, "Visible");
    CheckBlock(1, "Fallback"); /* scripts never run, so noscript is content */
    CheckBlock(2, "End");
    CHECK(g_doc.link_count == 0);
    CHECK(g_resolve_calls == 0);
}

static void test_anchor_statuses(void) {
    PARSE("<p><a name=\"top\">Anchor</a> <a href=\"/ok\">ok</a> "
          "<a href=\"javascript:alert(1)\">js</a> <a href=\"data:text/html,x\">data</a> "
          "<a href=\"mailto:a@b\">mail</a> <a href=\"invalid:x\">inv</a> "
          "<a href=\"long:x\">long</a> <a>plain</a></p>");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "Anchor ok js data mail inv long plain");
    CHECK(g_doc.link_count == 6);
    CheckLink(0, MOS_WEB_HTML_LINK_OK, "https://fake.test/ok");
    CheckLink(1, MOS_WEB_HTML_LINK_DENIED, "");
    CheckLink(2, MOS_WEB_HTML_LINK_DENIED, "");
    CheckLink(3, MOS_WEB_HTML_LINK_DENIED, "");
    CheckLink(4, MOS_WEB_HTML_LINK_INVALID, "");
    CheckLink(5, MOS_WEB_HTML_LINK_TOO_LONG, "");
    CHECK(g_resolve_calls == 6);
    /* Every rejected target keeps its visible text span. */
    CHECK(g_doc.span_count == 6);
    CheckSpan(0, 0, 0, 7, 2);
    CheckSpan(1, 1, 0, 10, 2);
    CheckSpan(2, 2, 0, 13, 4);
    CheckSpan(3, 3, 0, 18, 4);
    CheckSpan(4, 4, 0, 23, 3);
    CheckSpan(5, 5, 0, 27, 4);
    CHECK(mos_web_html_link_at(&g_doc, 0, 0) == -1);
    CHECK(mos_web_html_link_at(&g_doc, 0, 7) == 0);
    CHECK(mos_web_html_link_at(&g_doc, 0, 12) == -1);
    CHECK(mos_web_html_link_at(&g_doc, 0, 32) == -1);

    /* A resolver that returns OK with a non-http(s) target is not trusted. */
    ParseEx("<p><a href=\"/x\">x</a></p>", strlen("<p><a href=\"/x\">x</a></p>"), BadOkResolve,
            "https://fake.test/");
    CHECK(g_doc.link_count == 1);
    CheckLink(0, MOS_WEB_HTML_LINK_INVALID, "");
    CheckBlock(0, "x");

    /* No resolver: link text and spans stay, every target is non-openable. */
    ParseEx("<p><a href=\"/x\">x</a></p>", strlen("<p><a href=\"/x\">x</a></p>"), NULL,
            "https://fake.test/");
    CHECK(g_doc.link_count == 1);
    CheckLink(0, MOS_WEB_HTML_LINK_INVALID, "");
    CheckSpan(0, 0, 0, 0, 1);
    CHECK(g_doc.block_count == 1);

    /* Empty page / whitespace-only page: no readable text. */
    PARSE("<p>   </p><!-- x --><script>x</script>");
    CHECK(g_doc.block_count == 0);
    CHECK(g_doc.text_len == 0);
    CHECK(g_doc.link_count == 0);
}

static void test_url_resolution_shared(void) {
    const char* base = "https://example.com/dir/page?x=1";
    PARSE_SHARED("<p>"
                 "<a href=\"/root/path\">1</a> "
                 "<a href=\"relative.html\">2</a> "
                 "<a href=\"../up\">3</a> "
                 "<a href=\"//cdn.example.org/lib.js\">4</a> "
                 "<a href=\"https://other.example/abs#frag\">5</a> "
                 "<a href=\"?q=2\">6</a> "
                 "<a href=\"#section\">7</a> "
                 "<a href=\"\">8</a> "
                 "<a href=\"http://example.com/plain\">9</a> "
                 "<a href=\"http://192.168.1.5/x\">10</a> "
                 "<a href=\"javascript:alert(1)\">11</a> "
                 "<a href=\"data:text/plain,x\">12</a> "
                 "<a href=\"mailto:a@b\">13</a> "
                 "<a href=\"ftp://example.com/\">14</a> "
                 "<a href=\"https://user:pass@example.com/\">15</a> "
                 "<a href=\"https://example.com/a b\">16</a> "
                 "<a href=\"d\">17</a>"
                 "</p>",
                 base);
    CHECK(g_doc.block_count == 1);
    CHECK(g_doc.link_count == 17);
    CheckLink(0, MOS_WEB_HTML_LINK_OK, "https://example.com/root/path");
    CheckLink(1, MOS_WEB_HTML_LINK_OK, "https://example.com/dir/relative.html");
    CheckLink(2, MOS_WEB_HTML_LINK_OK, "https://example.com/up");
    CheckLink(3, MOS_WEB_HTML_LINK_OK, "https://cdn.example.org/lib.js");
    CheckLink(4, MOS_WEB_HTML_LINK_OK, "https://other.example/abs");
    CheckLink(5, MOS_WEB_HTML_LINK_OK, "https://example.com/dir/page?q=2");
    CheckLink(6, MOS_WEB_HTML_LINK_OK, "https://example.com/dir/page?x=1");
    CheckLink(7, MOS_WEB_HTML_LINK_OK, "https://example.com/dir/page?x=1");
    CheckLink(8, MOS_WEB_HTML_LINK_DENIED, "");
    CheckLink(9, MOS_WEB_HTML_LINK_OK, "http://192.168.1.5/x");
    CheckLink(10, MOS_WEB_HTML_LINK_DENIED, "");
    CheckLink(11, MOS_WEB_HTML_LINK_DENIED, "");
    CheckLink(12, MOS_WEB_HTML_LINK_DENIED, "");
    CheckLink(13, MOS_WEB_HTML_LINK_DENIED, "");
    CheckLink(14, MOS_WEB_HTML_LINK_INVALID, "");
    CheckLink(15, MOS_WEB_HTML_LINK_INVALID, "");
    CheckLink(16, MOS_WEB_HTML_LINK_OK, "https://example.com/dir/d");
    /* Every link text (the digits) is present in document order. */
    CHECK(g_doc.span_count == 17);
    for (uint32_t i = 0; i < 17; ++i) {
        CHECK(g_doc.links[i].status <= MOS_WEB_HTML_LINK_TOO_LONG);
        CHECK(g_doc.links[i].span_count == 1);
    }
    CHECK(mos_web_html_link_at(&g_doc, 0, 0) == 0);
    /* Rejected-scheme text remains tappable as a non-openable link entry. */
    {
        uint32_t off = 0;
        for (uint32_t i = 0; i < 17; ++i) {
            CHECK(mos_web_html_link_at(&g_doc, 0, off) == (int)i);
            off += g_doc.spans[i].text_length + 1; /* one space between links */
        }
    }
}

static void test_attributes_and_long_targets(void) {
    PARSE("<P>X <A HREF='/q?a=1&amp;b=2'>one</A> <a href=/plain>two</a> "
          "<a href=\"  /trim  \">three</a> <a href=\"/has space\">four</a></P>");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "X one two three four");
    CHECK(g_doc.link_count == 4);
    CheckLink(0, MOS_WEB_HTML_LINK_OK, "https://fake.test/q?a=1&b=2");
    CheckLink(1, MOS_WEB_HTML_LINK_OK, "https://fake.test/plain");
    CheckLink(2, MOS_WEB_HTML_LINK_OK, "https://fake.test/trim");
    /* Defensive parser validation rejects a literal space in a target even if
     * a resolver reports OK; the shared resolver rejects it earlier. */
    CheckLink(3, MOS_WEB_HTML_LINK_INVALID, "");

    /* href longer than the fixed attribute cap: TOO_LONG, resolver not called. */
    static char html[1400];
    char big[1200];
    memset(big, 'a', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    snprintf(html, sizeof(html), "<p><a href=\"%s\">txt</a></p>", big);
    ParseEx(html, strlen(html), FakeResolve, "https://fake.test/");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "txt");
    CHECK(g_doc.link_count == 1);
    CheckLink(0, MOS_WEB_HTML_LINK_TOO_LONG, "");
    CHECK(g_resolve_calls == 0);
    CheckSpan(0, 0, 0, 0, 3);
}

static void test_malformed_markup(void) {
    PARSE("<p>Hello <b>bold <i>italic</p><p>World");
    CHECK(g_doc.block_count == 2);
    CheckBlock(0, "Hello bold italic");
    CheckBlock(1, "World");

    /* Bare '<' that does not start a tag is literal text. */
    PARSE("a < b & c");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "a < b & c");

    /* A malformed <head> closes implicitly when body text/elements start. */
    PARSE("<head><title>T</title>Stray<p>Body</p>");
    CHECK(g_doc.block_count == 2);
    CheckBlock(0, "Stray");
    CheckBlock(1, "Body");

    /* Truncated tag/entity/CDATA/comment/libre markup is safe. */
    PARSE("<p>x</p><a href=\"/y\"");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "x");
    CHECK(g_doc.link_count == 0);
    PARSE("<p>&amp");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "&amp");
    PARSE("<p><![CDATA[abc");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "abc");
    PARSE("<p>a</p><!-- hidden");
    CHECK(g_doc.block_count == 1);
    CheckBlock(0, "a");

    /* Overlong tag: discarded at '>', following text is still parsed. */
    static char overlong[6000];
    memcpy(overlong, "<p>Hi</p><a href=\"", 18);
    size_t pos = 18;
    memset(overlong + pos, 'x', 5000);
    pos += 5000;
    memcpy(overlong + pos, "\">After</p>", 11);
    pos += 11;
    ParseEx(overlong, pos, FakeResolve, "https://fake.test/");
    CHECK(g_doc.block_count == 2);
    CheckBlock(0, "Hi");
    CheckBlock(1, "After");
    CHECK(g_doc.link_count == 0);
}

static void test_chunked_stream(void) {
    const char* html = "<h2>Chunk &amp; stream</h2><p>See <a href=\"/one#f\">one</a> and "
                       "<a href=\"/two\">two</a>.</p><p><![CDATA[a < b]]></p>";
    ParseEx(html, strlen(html), FakeResolve, "https://fake.test/");
    const uint32_t blocks = g_doc.block_count;
    const uint32_t links = g_doc.link_count;
    const uint32_t spans = g_doc.span_count;
    const uint32_t tlen = g_doc.text_len;
    char snapshot[4096];
    memcpy(snapshot, g_text, tlen < sizeof(snapshot) ? tlen : sizeof(snapshot));
    char url0[MOS_WEB_HTML_LINK_URL_MAX], url1[MOS_WEB_HTML_LINK_URL_MAX];
    snprintf(url0, sizeof(url0), "%s", g_doc.links[0].url);
    snprintf(url1, sizeof(url1), "%s", g_doc.links[1].url);

    DocReset();
    mos_web_html_options_t opt;
    memset(&opt, 0, sizeof(opt));
    opt.base_url = "https://fake.test/";
    opt.resolve_link = FakeResolve;
    CHECK(mos_web_html_parser_init(&g_parser, &g_doc, &opt));
    for (size_t i = 0; i < strlen(html); ++i) {
        mos_web_html_parser_feed(&g_parser, html + i, 1);
    }
    mos_web_html_parser_finish(&g_parser);
    CHECK(g_doc.block_count == blocks);
    CHECK(g_doc.link_count == links);
    CHECK(g_doc.span_count == spans);
    CHECK(g_doc.text_len == tlen);
    CHECK(memcmp(g_text, snapshot, tlen) == 0);
    CHECK(strcmp(g_doc.links[0].url, url0) == 0);
    CHECK(strcmp(g_doc.links[1].url, url1) == 0);
}

static void FeedRepeat(mos_web_html_parser_t* p, char c, size_t count) {
    char chunk[1024];
    memset(chunk, c, sizeof(chunk));
    while (count > 0) {
        const size_t n = count < sizeof(chunk) ? count : sizeof(chunk);
        mos_web_html_parser_feed(p, chunk, n);
        count -= n;
    }
}

static void test_bounds(void) {
    DocReset();
    mos_web_html_options_t opt;
    memset(&opt, 0, sizeof(opt));
    opt.base_url = "https://fake.test/";
    opt.resolve_link = FakeResolve;

    /* Text cap: halt cleanly at exactly MOS_WEB_HTML_TEXT_MAX bytes. */
    CHECK(mos_web_html_parser_init(&g_parser, &g_doc, &opt));
    mos_web_html_parser_feed(&g_parser, "<p>", 3);
    FeedRepeat(&g_parser, 'a', MOS_WEB_HTML_TEXT_MAX + 4096);
    mos_web_html_parser_finish(&g_parser);
    CHECK((g_doc.flags & MOS_WEB_HTML_DOC_TRUNCATED_OUTPUT) != 0);
    CHECK(g_doc.block_count == 1);
    CHECK(g_doc.blocks[0].text_length == MOS_WEB_HTML_TEXT_MAX);
    CHECK(g_doc.text_len == MOS_WEB_HTML_TEXT_MAX);

    /* Block cap: stop at the fixed block limit. */
    DocReset();
    CHECK(mos_web_html_parser_init(&g_parser, &g_doc, &opt));
    for (int i = 0; i < 2100; ++i) {
        mos_web_html_parser_feed(&g_parser, "<p>x</p>", 8);
        if (g_parser.halted) break;
    }
    mos_web_html_parser_finish(&g_parser);
    CHECK((g_doc.flags & MOS_WEB_HTML_DOC_TRUNCATED_OUTPUT) != 0);
    CHECK(g_doc.block_count == MOS_WEB_HTML_BLOCKS_MAX);
    for (uint32_t i = 0; i < g_doc.block_count; ++i) {
        CHECK(g_doc.blocks[i].text_length == 1);
    }

    /* Link cap: stop at the fixed link limit. */
    DocReset();
    CHECK(mos_web_html_parser_init(&g_parser, &g_doc, &opt));
    {
        const char* const link_html = "<a href=\"/n\">x</a>";
        for (int i = 0; i < 300; ++i) {
            mos_web_html_parser_feed(&g_parser, link_html, strlen(link_html));
            if (g_parser.halted) break;
        }
    }
    mos_web_html_parser_finish(&g_parser);
    CHECK((g_doc.flags & MOS_WEB_HTML_DOC_TRUNCATED_OUTPUT) != 0);
    CHECK(g_doc.link_count == MOS_WEB_HTML_LINKS_MAX);
    CHECK(g_doc.span_count <= MOS_WEB_HTML_SPANS_MAX);

    /* Input cap: only the prefix is parsed; later content is ignored. */
    {
        static char input[MOS_WEB_HTML_INPUT_MAX + 32];
        memset(input, ' ', MOS_WEB_HTML_INPUT_MAX);
        const char* tail = "<p>late</p>";
        memcpy(input + MOS_WEB_HTML_INPUT_MAX, tail, strlen(tail));
        const size_t len = MOS_WEB_HTML_INPUT_MAX + strlen(tail);
        DocReset();
        CHECK(mos_web_html_parser_init(&g_parser, &g_doc, &opt));
        mos_web_html_parser_feed(&g_parser, input, len);
        mos_web_html_parser_finish(&g_parser);
        CHECK((g_doc.flags & MOS_WEB_HTML_DOC_TRUNCATED_INPUT) != 0);
        CHECK(g_doc.block_count == 0);
        CHECK(g_doc.text_len == 0);
    }
}

int main(void) {
    test_text_and_link_spans();
    test_whitespace_reader_rules();
    test_adjacent_and_nested_links();
    test_entities_cdata_comments();
    test_headings_lists_quote_pre();
    test_images_alt_only();
    test_scripts_styles_forms_excluded();
    test_anchor_statuses();
    test_url_resolution_shared();
    test_attributes_and_long_targets();
    test_malformed_markup();
    test_chunked_stream();
    test_bounds();
    if (g_failures == 0) {
        printf("web_html_parser host test: PASS\n");
    } else {
        printf("web_html_parser host test: %d failure(s)\n", g_failures);
    }
    return g_failures ? 1 : 0;
}
