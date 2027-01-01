/* Host tests for the Web fetch pure modules (P2-11a): URL resolution,
 * Content-Type/status policy, session cookie jar and the redirect/cap/cancel
 * engine driven by a fake transport. No network, no ESP-IDF.
 * Run with host_test/run.sh (on Linux, plain cc). */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mos_net.h"
#include "mos_net_cookie.h"
#include "mos_net_fetch_core.h"
#include "mos_net_fetch_policy.h"
#include "mos_net_internal.h"

static int g_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

#define CHECK_STR(got, want)                                                          \
    do {                                                                              \
        const char* g_ = (got);                                                       \
        const char* w_ = (want);                                                      \
        if (strcmp(g_, w_) != 0) {                                                    \
            printf("FAIL %s:%d: got \"%s\" want \"%s\"\n", __FILE__, __LINE__, g_, w_); \
            ++g_failures;                                                             \
        }                                                                             \
    } while (0)

/* ------------------------------------------------------------------------- */
/* URL resolution, Content-Type and status policy                             */
/* ------------------------------------------------------------------------- */

static void resolve_case(const char* base, const char* ref, const char* want) {
    char out[512];
    mos_net_url_resolve_t rc = mos_net_url_resolve(base, ref, out, sizeof(out));
    if (rc != MOS_NET_URL_RESOLVE_OK) {
        printf("FAIL resolve %s + %s: rc=%d\n", base ? base : "(null)", ref, (int)rc);
        ++g_failures;
        return;
    }
    if (strcmp(out, want) != 0) {
        printf("FAIL resolve %s + %s: got \"%s\" want \"%s\"\n",
               base ? base : "(null)", ref, out, want);
        ++g_failures;
    }
}

static void test_url_resolve(void) {
    const char* base = "https://example.com/a/b/c?x=1";
    resolve_case(base, "d", "https://example.com/a/b/d");
    resolve_case(base, "./d", "https://example.com/a/b/d");
    resolve_case(base, "../d", "https://example.com/a/d");
    resolve_case(base, "../../../../d", "https://example.com/d");
    resolve_case(base, "/root", "https://example.com/root");
    resolve_case(base, "//other.com/p", "https://other.com/p");
    resolve_case(base, "?q=2", "https://example.com/a/b/c?q=2");
    resolve_case(base, "#frag", "https://example.com/a/b/c?x=1");
    resolve_case(base, "d#frag", "https://example.com/a/b/d");
    resolve_case(base, "https://other.com", "https://other.com/");
    resolve_case(base, "https://other.com/x/../y/?q=1", "https://other.com/y/?q=1");
    resolve_case(base, "HTTPS://Other.com/x", "https://Other.com/x");
    resolve_case(base, "http://192.168.1.5:8080/x", "http://192.168.1.5:8080/x");
    resolve_case(base, "https://example.com:443/z", "https://example.com/z");
    resolve_case("https://[::1]:8443/a/b", "c", "https://[::1]:8443/a/c");
    resolve_case("https://[::1]:8443/a/b", "//example.com/x", "https://example.com/x");
    resolve_case("https://example.com/dir/page", "x?y=1", "https://example.com/dir/x?y=1");
    resolve_case(NULL, "https://example.com/x", "https://example.com/x");
    resolve_case(NULL, "HTTP://example.com/x", "http://example.com/x");

    char out[64];
    CHECK(mos_net_url_resolve(base, "mailto:x@example.com", out, sizeof(out)) ==
          MOS_NET_URL_RESOLVE_SCHEME);
    CHECK(mos_net_url_resolve(base, "ftp://example.com/", out, sizeof(out)) ==
          MOS_NET_URL_RESOLVE_SCHEME);
    CHECK(mos_net_url_resolve(base, "javascript:alert(1)", out, sizeof(out)) ==
          MOS_NET_URL_RESOLVE_SCHEME);
    CHECK(mos_net_url_resolve(base, "https://user:pass@example.com/", out, sizeof(out)) ==
          MOS_NET_URL_RESOLVE_BAD);
    CHECK(mos_net_url_resolve(base, "https://example.com/a b", out, sizeof(out)) ==
          MOS_NET_URL_RESOLVE_BAD);
    CHECK(mos_net_url_resolve(base, "https://example.com/a\r\nX: y", out, sizeof(out)) ==
          MOS_NET_URL_RESOLVE_BAD);
    CHECK(mos_net_url_resolve(NULL, "/relative", out, sizeof(out)) ==
          MOS_NET_URL_RESOLVE_BAD);
    CHECK(mos_net_url_resolve(NULL, "https://example.com/a", out, sizeof(out)) ==
          MOS_NET_URL_RESOLVE_OK);
    CHECK(mos_net_url_resolve(base, "d", out, 8) == MOS_NET_URL_RESOLVE_BAD);

    /* Over-long paths are refused rather than truncated. */
    char long_ref[600];
    memset(long_ref, 'a', sizeof(long_ref) - 1);
    long_ref[sizeof(long_ref) - 1] = '\0';
    CHECK(mos_net_url_resolve(base, long_ref, out, sizeof(out)) ==
          MOS_NET_URL_RESOLVE_BAD);

    /* The public link resolver (used by P2-11c for tapped links) applies the
     * same policy, returns DENIED for another scheme/public http and strips
     * fragments. */
    char link[256];
    CHECK(mos_net_fetch_resolve_link("https://example.com/dir/page", "../x#sec", link,
                                     sizeof(link)) == MOS_NET_OK);
    CHECK_STR(link, "https://example.com/x");
    CHECK(mos_net_fetch_resolve_link("https://example.com/dir/page", "mailto:a@b", link,
                                     sizeof(link)) == MOS_NET_ERR_DENIED);
    CHECK(mos_net_fetch_resolve_link("https://example.com/dir/page", "http://example.com/x",
                                     link, sizeof(link)) == MOS_NET_ERR_DENIED);
    CHECK(mos_net_fetch_resolve_link("https://example.com/dir/page", "http://192.168.1.5/x",
                                     link, sizeof(link)) == MOS_NET_OK);
    CHECK(mos_net_fetch_resolve_link("https://example.com/dir/page", "bad url", link,
                                     sizeof(link)) == MOS_NET_ERR_ARG);
    CHECK(mos_net_fetch_resolve_link(NULL, "x", link, sizeof(link)) == MOS_NET_ERR_ARG);

    /* The public/private policy is still the existing mos_net_url policy. */
    CHECK(mos_net_url_allowed("https://example.com/x"));
    CHECK(mos_net_url_allowed("http://192.168.1.5/x"));
    CHECK(!mos_net_url_allowed("http://example.com/x"));
    char resolved[256];
    CHECK(mos_net_url_resolve(base, "http://example.com/x", resolved, sizeof(resolved)) ==
          MOS_NET_URL_RESOLVE_OK);
    CHECK(!mos_net_url_allowed(resolved));
}

static void test_content_and_status(void) {
    CHECK(mos_net_content_type_classify(NULL) == MOS_NET_CONTENT_NONE);
    CHECK(mos_net_content_type_classify("") == MOS_NET_CONTENT_NONE);
    CHECK(mos_net_content_type_classify("  ") == MOS_NET_CONTENT_NONE);
    CHECK(mos_net_content_type_classify("text/html") == MOS_NET_CONTENT_HTML);
    CHECK(mos_net_content_type_classify("text/html; charset=UTF-8") == MOS_NET_CONTENT_HTML);
    CHECK(mos_net_content_type_classify(" TEXT/HTML ; charset=x") == MOS_NET_CONTENT_HTML);
    CHECK(mos_net_content_type_classify("application/xhtml+xml") == MOS_NET_CONTENT_XHTML);
    CHECK(mos_net_content_type_classify("application/xhtml+xml;charset=utf-8") ==
          MOS_NET_CONTENT_XHTML);
    CHECK(mos_net_content_type_classify("text/plain") == MOS_NET_CONTENT_TEXT);
    CHECK(mos_net_content_type_classify("application/json") == MOS_NET_CONTENT_UNSUPPORTED);
    CHECK(mos_net_content_type_classify("text/css") == MOS_NET_CONTENT_UNSUPPORTED);
    CHECK(mos_net_content_type_classify("text/htmlx") == MOS_NET_CONTENT_UNSUPPORTED);
    CHECK(mos_net_content_type_classify("text/html\r\nX: y") == MOS_NET_CONTENT_UNSUPPORTED);
    char long_type[300];
    memset(long_type, 'a', sizeof(long_type) - 1);
    long_type[sizeof(long_type) - 1] = '\0';
    CHECK(mos_net_content_type_classify(long_type) == MOS_NET_CONTENT_UNSUPPORTED);

    CHECK(mos_net_content_encoding_identity(NULL));
    CHECK(mos_net_content_encoding_identity(""));
    CHECK(mos_net_content_encoding_identity(" identity "));
    CHECK(mos_net_content_encoding_identity("IDENTITY"));
    CHECK(!mos_net_content_encoding_identity("gzip"));
    CHECK(!mos_net_content_encoding_identity("gzip, identity"));
    CHECK(!mos_net_content_encoding_identity("deflate"));
    CHECK(!mos_net_content_encoding_identity("identity\r\n"));

    CHECK(mos_net_redirect_status(301));
    CHECK(mos_net_redirect_status(302));
    CHECK(mos_net_redirect_status(303));
    CHECK(mos_net_redirect_status(307));
    CHECK(mos_net_redirect_status(308));
    CHECK(!mos_net_redirect_status(300));
    CHECK(!mos_net_redirect_status(304));
    CHECK(!mos_net_redirect_status(200));

    CHECK(mos_net_http_status_error(200) == MOS_NET_OK);
    CHECK(mos_net_http_status_error(204) == MOS_NET_OK);
    CHECK(mos_net_http_status_error(301) == MOS_NET_ERR_HTTP);
    CHECK(mos_net_http_status_error(401) == MOS_NET_ERR_AUTH);
    CHECK(mos_net_http_status_error(403) == MOS_NET_ERR_AUTH);
    CHECK(mos_net_http_status_error(404) == MOS_NET_ERR_HTTP);
    CHECK(mos_net_http_status_error(500) == MOS_NET_ERR_HTTP);
    CHECK_STR(mos_net_content_str(MOS_NET_CONTENT_HTML), "html");
    CHECK_STR(mos_net_content_str(MOS_NET_CONTENT_UNSUPPORTED), "unsupported");
}

/* ------------------------------------------------------------------------- */
/* Cookie jar                                                                 */
/* ------------------------------------------------------------------------- */

static void test_cookie_parse_date(void) {
    int64_t t = 0;
    CHECK(mos_net_cookie_parse_http_date("Wed, 21 Oct 2015 07:28:00 GMT", &t));
    CHECK(t == 1445412480);
    CHECK(mos_net_cookie_parse_http_date("Sunday, 06-Nov-94 08:49:37 GMT", &t));
    CHECK(t == 784111777);
    CHECK(mos_net_cookie_parse_http_date("Sun Nov  6 08:49:37 1994", &t));
    CHECK(t == 784111777);
    CHECK(mos_net_cookie_parse_http_date(" Thu, 01 Jan 1970 00:00:00 UTC ", &t));
    CHECK(t == 0);
    CHECK(mos_net_cookie_parse_http_date("29 Feb 2024 12:00:00 GMT", &t));
    CHECK(!mos_net_cookie_parse_http_date("29 Feb 2025 12:00:00 GMT", &t));
    CHECK(!mos_net_cookie_parse_http_date("garbage", &t));
    CHECK(!mos_net_cookie_parse_http_date("Wed, 32 Jan 2020 00:00:00 GMT", &t));
    CHECK(!mos_net_cookie_parse_http_date("Wed, 01 Jan 2020 25:00:00 GMT", &t));
    CHECK(!mos_net_cookie_parse_http_date(NULL, &t));
    CHECK(!mos_net_cookie_parse_http_date("Wed, 01 Jan 2020 00:00:00 GMT", NULL));
}

static void test_cookie_jar(void) {
    mos_net_cookie_jar_t jar;
    memset(&jar, 0, sizeof(jar));
    char header[1024];

    /* Basic session cookie, host-only, default path. */
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/dir/page", "sid=abc; HttpOnly",
                                1000, 1000000));
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/dir/other", 1000, header,
                                sizeof(header)) == 7);
    CHECK_STR(header, "sid=abc");
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/other", 1000, header,
                                sizeof(header)) == 0);
    CHECK_STR(header, "");
    CHECK(mos_net_cookie_header(&jar, "sub.example.com", true, "/dir/page", 1000, header,
                                sizeof(header)) == 0);
    CHECK(mos_net_cookie_header(&jar, "other.com", true, "/dir/page", 1000, header,
                                sizeof(header)) == 0);
    /* Not Secure, so the private-http host may send it. */
    CHECK(mos_net_cookie_header(&jar, "example.com", false, "/dir/page", 1000, header,
                                sizeof(header)) == 7);

    /* Domain cookie reaches subdomains but not unrelated hosts. */
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                "pref=1; Domain=.example.com; Path=/", 1000, 1000000));
    CHECK(mos_net_cookie_header(&jar, "sub.example.com", true, "/", 1000, header,
                                sizeof(header)) == 6);
    CHECK_STR(header, "pref=1");
    CHECK(mos_net_cookie_header(&jar, "notexample.com", true, "/", 1000, header,
                                sizeof(header)) == 0);
    CHECK(mos_net_cookie_header(&jar, "example.com.evil.com", true, "/", 1000, header,
                                sizeof(header)) == 0);
    /* Cross-domain and public-suffix Domain attributes are rejected. */
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                 "evil=1; Domain=evil.com", 1000, 1000000));
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", true, "/", "tld=1; Domain=com", 1000,
                                 1000000));
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                 "x=1; Domain=example.com", 1000, 1000000));

    /* Path scoping and default path. */
    mos_net_cookie_jar_clear(&jar);
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/app/page",
                                "app=1; Path=/app", 1000, 1000000));
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/app", 1000, header,
                                sizeof(header)) == 5);
    CHECK_STR(header, "app=1");
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/app/x", 1000, header,
                                sizeof(header)) == 5);
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/application", 1000, header,
                                sizeof(header)) == 0);
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 1000, header,
                                sizeof(header)) == 0);
    mos_net_cookie_jar_clear(&jar);
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/a/b?q=1", "def=1", 1000,
                                1000000));
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/a/c", 1000, header,
                                sizeof(header)) == 5);
    CHECK_STR(header, "def=1");
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/b", 1000, header,
                                sizeof(header)) == 0);

    /* Secure cookies only go over https and cannot be set over http. */
    mos_net_cookie_jar_clear(&jar);
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/", "s=1; Secure; Path=/", 1000,
                                1000000));
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 1000, header,
                                sizeof(header)) == 3);
    CHECK(mos_net_cookie_header(&jar, "example.com", false, "/", 1000, header,
                                sizeof(header)) == 0);
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", false, "/", "s2=2; Secure", 1000,
                                 1000000));

    /* Max-Age wins over Expires; zero/negative deletes. */
    mos_net_cookie_jar_clear(&jar);
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                "t=1; Max-Age=10; Expires=Wed, 21 Oct 2015 07:28:00 GMT", 1000,
                                1000000));
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 10999, header,
                                sizeof(header)) == 3);
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 11000, header,
                                sizeof(header)) == 0);
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 12000, header,
                                sizeof(header)) == 0);
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/", "t=1; Max-Age=0", 13000,
                                1000000));
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 13000, header,
                                sizeof(header)) == 0);
    /* Expires uses the wall clock when available. */
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                "e=1; Expires=Tue, 14 Nov 2023 22:15:00 GMT", 5000,
                                1700000000));
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 5000, header,
                                sizeof(header)) == 3);
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 104999, header,
                                sizeof(header)) == 3);
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 105000, header,
                                sizeof(header)) == 0);
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                "past=1; Expires=Wed, 21 Oct 2015 07:28:00 GMT", 5000,
                                1700000000));
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 5000, header,
                                sizeof(header)) == 0);
    /* No wall clock: an Expires cookie is kept for the session. */
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                "nw=1; Expires=Wed, 21 Oct 2015 07:28:00 GMT", 5000, 0));
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 900000, header,
                                sizeof(header)) == 4);
    CHECK_STR(header, "nw=1");

    /* Clear. */
    mos_net_cookie_jar_clear(&jar);
    CHECK(jar.count == 0);
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 0, header, sizeof(header)) ==
          0);

    /* Reject controls, oversized names/values, and oversized headers. */
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", true, "/", "bad=va\x01lue", 0, 0));
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", true, "/", "bad=va\r\nlue", 0, 0));
    char big[300];
    memset(big, 'x', sizeof(big));
    big[sizeof(big) - 1] = '\0';
    char line[400];
    snprintf(line, sizeof(line), "big=%s", big);
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", true, "/", line, 0, 0));
    char name[80];
    memset(name, 'n', sizeof(name));
    name[sizeof(name) - 1] = '\0';
    snprintf(line, sizeof(line), "%s=v", name);
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", true, "/", line, 0, 0));
    char huge[MOS_NET_COOKIE_HEADER_INPUT_MAX + 32];
    memset(huge, 'a', sizeof(huge) - 1);
    huge[sizeof(huge) - 1] = '\0';
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", true, "/", huge, 0, 0));
    CHECK(!mos_net_cookie_ingest(&jar, "127.0.0.1", true, "/",
                                 "ip=1; Domain=127.0.0.1", 0, 0));
    CHECK(mos_net_cookie_ingest(&jar, "127.0.0.1", true, "/", "ip=1; Path=/", 0, 0));

    /* __Host- / __Secure- prefixes. */
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                "__Host-a=1; Secure; Path=/", 0, 0));
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                 "__Host-b=1; Secure; Path=/x", 0, 0));
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                 "__Host-c=1; Secure; Domain=example.com; Path=/", 0, 0));
    CHECK(!mos_net_cookie_ingest(&jar, "example.com", true, "/", "__Secure-d=1; Path=/", 0,
                                 0));
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/",
                                "__Secure-e=1; Secure; Path=/", 0, 0));

    /* Bounded count: the oldest cookie is evicted, never unbounded memory. */
    mos_net_cookie_jar_clear(&jar);
    for (int i = 0; i < MOS_NET_COOKIE_MAX + 1; ++i) {
        char cookie[32];
        snprintf(cookie, sizeof(cookie), "c%d=1; Path=/", i);
        CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/x", cookie, 1000, 0));
    }
    CHECK(jar.count == MOS_NET_COOKIE_MAX);
    {
        size_t len = mos_net_cookie_header(&jar, "example.com", true, "/x", 1000, header,
                                           sizeof(header));
        CHECK(len > 0);
        CHECK(strstr(header, "c0=1") == NULL);
        CHECK(strstr(header, "c1=1") != NULL);
        CHECK(strstr(header, "c8=1") != NULL);
    }
    /* Cookie header never splits a cookie and respects the output cap. */
    mos_net_cookie_jar_clear(&jar);
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/", "aa=1", 0, 0));
    CHECK(mos_net_cookie_ingest(&jar, "example.com", true, "/", "bb=2", 0, 0));
    memset(header, 'x', sizeof(header));
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 0, header, 8) == 4);
    CHECK_STR(header, "aa=1");
    CHECK(mos_net_cookie_header(&jar, "example.com", true, "/", 0, header, 1) == 0);
    CHECK_STR(header, "");
}

/* ------------------------------------------------------------------------- */
/* Fake single-hop transport                                                 */
/* ------------------------------------------------------------------------- */

#define FAKE_MAX_RESPONSES 16
#define FAKE_MAX_URL MOS_NET_FETCH_URL_MAX
#define FAKE_HEADERS_CAP 2048

typedef struct {
    int status;
    const char* content_type;
    const char* content_encoding;
    const char* location;
    const char* set_cookie;
    const uint8_t* body;
    size_t body_len;
    unsigned char fill;
    bool use_fill;
    size_t chunk_size;
    mos_net_err_t error;
    bool error_only;
    uint64_t advance_ms;
    uint64_t advance_after_ms;
    bool transport_truncated;
} fake_response_t;

typedef struct {
    uint64_t now_ms;
    int64_t wall_s;
    fake_response_t responses[FAKE_MAX_RESPONSES];
    int response_count;
    int call_count;
    char seen_url[FAKE_MAX_RESPONSES][FAKE_MAX_URL];
    char seen_headers[FAKE_MAX_RESPONSES][FAKE_HEADERS_CAP];
    uint32_t seen_timeout[FAKE_MAX_RESPONSES];
} fake_state_t;

static unsigned char g_fill_chunk[1024];

static bool fake_event(mos_net_http_cb_t cb, void* ctx, mos_net_http_event_t event,
                       int status, const char* name, const char* value,
                       const uint8_t* data, size_t len, size_t total) {
    if (cb == NULL) {
        return true;
    }
    mos_net_http_chunk_t chunk;
    memset(&chunk, 0, sizeof(chunk));
    chunk.event = event;
    chunk.status = status;
    chunk.header_name = name;
    chunk.header_value = value;
    chunk.data = data;
    chunk.len = len;
    chunk.total = total;
    return cb(&chunk, ctx);
}

static mos_net_err_t fake_get(void* ctx, const char* url, const char* headers_blob,
                              uint32_t timeout_ms, mos_net_http_cb_t cb, void* cb_ctx,
                              mos_net_http_result_t* out) {
    fake_state_t* s = (fake_state_t*)ctx;
    memset(out, 0, sizeof(*out));
    if (s == NULL || url == NULL) {
        return MOS_NET_ERR_ARG;
    }
    int idx = s->call_count;
    if (idx < FAKE_MAX_RESPONSES) {
        snprintf(s->seen_url[idx], sizeof(s->seen_url[idx]), "%s", url);
        snprintf(s->seen_headers[idx], sizeof(s->seen_headers[idx]), "%s",
                 headers_blob != NULL ? headers_blob : "");
        s->seen_timeout[idx] = timeout_ms;
    }
    ++s->call_count;
    if (idx >= s->response_count) {
        return MOS_NET_ERR_IO;
    }
    fake_response_t* r = &s->responses[idx];
    s->now_ms += r->advance_ms;
    if (r->error_only) {
        s->now_ms += r->advance_after_ms;
        out->error = r->error;
        return r->error;
    }
    bool aborted = false;
    if (r->content_type != NULL) {
        aborted = !fake_event(cb, cb_ctx, MOS_NET_HTTP_HEADER, 0, "Content-Type",
                              r->content_type, NULL, 0, 0);
    }
    if (!aborted && r->content_encoding != NULL) {
        aborted = !fake_event(cb, cb_ctx, MOS_NET_HTTP_HEADER, 0, "Content-Encoding",
                              r->content_encoding, NULL, 0, 0);
    }
    if (!aborted && r->location != NULL) {
        aborted = !fake_event(cb, cb_ctx, MOS_NET_HTTP_HEADER, 0, "Location", r->location,
                              NULL, 0, 0);
    }
    if (!aborted && r->set_cookie != NULL) {
        aborted = !fake_event(cb, cb_ctx, MOS_NET_HTTP_HEADER, 0, "Set-Cookie",
                              r->set_cookie, NULL, 0, 0);
    }
    out->status = r->status;
    if (!aborted) {
        aborted = !fake_event(cb, cb_ctx, MOS_NET_HTTP_STATUS, r->status, NULL, NULL, NULL,
                              0, 0);
    }
    if (!aborted && r->body_len > 0) {
        size_t offset = 0;
        size_t chunk_size = r->chunk_size;
        if (chunk_size == 0) {
            chunk_size = r->use_fill ? sizeof(g_fill_chunk) : r->body_len;
        }
        while (offset < r->body_len) {
            size_t take = r->body_len - offset;
            if (take > chunk_size) {
                take = chunk_size;
            }
            if (r->use_fill) {
                if (take > sizeof(g_fill_chunk)) {
                    take = sizeof(g_fill_chunk);
                }
                memset(g_fill_chunk, r->fill, take);
                out->rx_bytes += take;
                bool keep = fake_event(cb, cb_ctx, MOS_NET_HTTP_DATA, 0, NULL, NULL,
                                       g_fill_chunk, take, offset + take);
                offset += take;
                if (!keep) {
                    aborted = true;
                    break;
                }
            } else {
                const uint8_t* data = r->body + offset;
                out->rx_bytes += take;
                bool keep = fake_event(cb, cb_ctx, MOS_NET_HTTP_DATA, 0, NULL, NULL, data,
                                       take, offset + take);
                offset += take;
                if (!keep) {
                    aborted = true;
                    break;
                }
            }
        }
    }
    if (!aborted) {
        aborted = !fake_event(cb, cb_ctx, MOS_NET_HTTP_END, r->status, NULL, NULL, NULL, 0,
                              0);
    }
    s->now_ms += r->advance_after_ms;
    if (aborted) {
        out->error = MOS_NET_ERR_ABORTED;
        return MOS_NET_ERR_ABORTED;
    }
    if (r->transport_truncated) {
        out->truncated = true;
    }
    out->error = r->error;
    return r->error;
}

static uint64_t fake_now_ms(void* ctx) { return ((fake_state_t*)ctx)->now_ms; }
static int64_t fake_wall_now_s(void* ctx) { return ((fake_state_t*)ctx)->wall_s; }

static mos_net_fetch_transport_t fake_transport(fake_state_t* s) {
    mos_net_fetch_transport_t t;
    memset(&t, 0, sizeof(t));
    t.ctx = s;
    t.get = fake_get;
    t.now_ms = fake_now_ms;
    t.wall_now_s = fake_wall_now_s;
    return t;
}

static void fake_add(fake_state_t* s, fake_response_t r) {
    if (s->response_count < FAKE_MAX_RESPONSES) {
        s->responses[s->response_count++] = r;
    }
}

static fake_response_t fake_page(const char* content_type, const char* body) {
    fake_response_t r;
    memset(&r, 0, sizeof(r));
    r.status = 200;
    r.content_type = content_type;
    r.body = (const uint8_t*)body;
    r.body_len = body != NULL ? strlen(body) : 0;
    return r;
}

static bool fake_has_substring(const char* text, const char* needle) {
    return strstr(text, needle) != NULL;
}

/* ------------------------------------------------------------------------- */
/* Fetch engine tests                                                        */
/* ------------------------------------------------------------------------- */

#define SINK_MAX (MOS_NET_FETCH_MAX_RESPONSE + 16)
static uint8_t g_sink_buf[SINK_MAX];

typedef struct {
    size_t len;
    bool bad_total;
    bool cancel_on_first;
    mos_net_fetch_cancel_t* cancel;
    size_t fail_after; /* return false once this many bytes were seen */
} sink_t;

static bool sink_cb(const uint8_t* data, size_t len, size_t total, void* ctx) {
    sink_t* s = (sink_t*)ctx;
    if (total != s->len + len) {
        s->bad_total = true;
    }
    if (s->cancel_on_first && s->cancel != NULL) {
        mos_net_fetch_cancel(s->cancel);
    }
    if (len > 0) {
        if (s->len + len > sizeof(g_sink_buf)) {
            s->bad_total = true;
        } else {
            memcpy(g_sink_buf + s->len, data, len);
            s->len += len;
        }
    }
    if (s->fail_after > 0 && s->len >= s->fail_after) {
        return false;
    }
    return true;
}

typedef struct {
    fake_state_t fake;
    mos_net_cookie_jar_t jar;
    mos_net_fetch_transport_t transport;
    sink_t sink;
    mos_net_fetch_result_t res;
} fixture_t;

static void fixture_init(fixture_t* f) {
    memset(f, 0, sizeof(*f));
    f->transport = fake_transport(&f->fake);
}

static mos_net_err_t run_fetch(fixture_t* f, const char* url, uint32_t timeout_ms,
                               mos_net_fetch_cancel_t* cancel) {
    return mos_net_fetch_run(&f->jar, &f->transport, url, timeout_ms, cancel,
                             sink_cb, &f->sink, &f->res);
}

static void test_fetch_simple(void) {
    fixture_t f;
    fixture_init(&f);
    fake_response_t r = fake_page("text/html; charset=utf-8", "hello");
    r.chunk_size = 2;
    fake_add(&f.fake, r);
    mos_net_err_t err = run_fetch(&f, "https://example.com/page", 20000, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(f.res.status == 200);
    CHECK(f.res.content == MOS_NET_CONTENT_HTML);
    CHECK_STR(f.res.content_type, "text/html; charset=utf-8");
    CHECK_STR(f.res.final_url, "https://example.com/page");
    CHECK(f.res.rx_bytes == 5 && f.sink.len == 5 && !f.sink.bad_total);
    CHECK(memcmp(g_sink_buf, "hello", 5) == 0);
    CHECK(!f.res.truncated && f.res.redirects == 0 && f.res.error == MOS_NET_OK);
    CHECK(f.fake.call_count == 1);
    CHECK(f.fake.seen_timeout[0] >= 1000 && f.fake.seen_timeout[0] <= 20000);
    CHECK(fake_has_substring(f.fake.seen_headers[0],
                             "User-Agent: Mozilla/5.0 (compatible; mOS Web/0.1)"));
    CHECK(fake_has_substring(f.fake.seen_headers[0],
                             "Accept: text/html,application/xhtml+xml,text/plain"));
    CHECK(fake_has_substring(f.fake.seen_headers[0], "Accept-Encoding: identity"));
    CHECK(!fake_has_substring(f.fake.seen_headers[0], "Cookie:"));

    /* Uppercase scheme and a fragment normalize on entry. */
    fixture_init(&f);
    fake_add(&f.fake, fake_page("text/plain", "ok"));
    err = run_fetch(&f, "HTTPS://Example.com/a#frag", 0, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK_STR(f.res.final_url, "https://Example.com/a");
    CHECK_STR(f.res.content_type, "text/plain");

    /* 204 is a legitimate empty success; it never needs a Content-Type. */
    fixture_init(&f);
    fake_response_t empty;
    memset(&empty, 0, sizeof(empty));
    empty.status = 204;
    fake_add(&f.fake, empty);
    err = run_fetch(&f, "https://example.com/empty", 5000, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(f.res.status == 204 && f.res.rx_bytes == 0 &&
          f.res.content == MOS_NET_CONTENT_NONE);
}

static void test_fetch_redirects_and_cookies(void) {
    fixture_t f;
    fixture_init(&f);
    fake_response_t r1 = fake_page("text/html", "redirect body");
    r1.status = 302;
    r1.location = "/next";
    r1.set_cookie = "s1=one; Path=/";
    fake_add(&f.fake, r1);
    fake_response_t r2 = fake_page("text/html", "redirect body 2");
    r2.status = 301;
    r2.location = "https://b.example/landing";
    r2.set_cookie = "s2=two; Path=/; Secure";
    fake_add(&f.fake, r2);
    fake_response_t r3 = fake_page("text/html", "redirect body 3");
    r3.status = 303;
    r3.location = "/final";
    r3.set_cookie = "s3=three; Path=/";
    fake_add(&f.fake, r3);
    fake_add(&f.fake, fake_page("text/plain", "done"));

    mos_net_err_t err = run_fetch(&f, "https://a.example/start", 20000, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(f.res.status == 200 && f.res.redirects == 3);
    CHECK_STR(f.res.final_url, "https://b.example/final");
    CHECK(f.res.content == MOS_NET_CONTENT_TEXT);
    CHECK_STR(f.res.content_type, "text/plain");
    CHECK(f.res.rx_bytes == 4 && f.sink.len == 4);
    CHECK(memcmp(g_sink_buf, "done", 4) == 0);
    CHECK(f.fake.call_count == 4);
    CHECK_STR(f.fake.seen_url[1], "https://a.example/next");
    CHECK_STR(f.fake.seen_url[2], "https://b.example/landing");
    CHECK_STR(f.fake.seen_url[3], "https://b.example/final");
    /* Cookie set by the first hop is sent to the same host/path only. */
    CHECK(fake_has_substring(f.fake.seen_headers[1], "Cookie: s1=one"));
    /* The a.example cookies are not leaked across hosts. */
    CHECK(!fake_has_substring(f.fake.seen_headers[2], "s1=one"));
    CHECK(!fake_has_substring(f.fake.seen_headers[2], "s2=two"));
    /* A cookie set by the b.example hop is sent there on the next hop. */
    CHECK(fake_has_substring(f.fake.seen_headers[3], "Cookie: s3=three"));
    CHECK(!fake_has_substring(f.fake.seen_headers[3], "s1=one"));
    /* Redirect bodies were never delivered. */
    CHECK(strstr((const char*)g_sink_buf, "redirect") == NULL);

    /* Same host, second cookie from a later hop accumulates. */
    fixture_init(&f);
    fake_response_t a = fake_page("text/html", "");
    a.status = 302;
    a.location = "/two";
    a.set_cookie = "x=1; Path=/";
    fake_add(&f.fake, a);
    fake_response_t b = fake_page("text/html", "");
    b.status = 307;
    b.location = "/three";
    b.set_cookie = "y=2; Path=/";
    fake_add(&f.fake, b);
    fake_add(&f.fake, fake_page("text/html", "z"));
    err = run_fetch(&f, "https://same.example/one", 20000, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(f.res.redirects == 2 && f.res.status == 200);
    CHECK(fake_has_substring(f.fake.seen_headers[2], "Cookie: x=1; y=2"));

    /* Expired cookies are not sent on a later fetch; clearing drops all. */
    fixture_init(&f);
    fake_add(&f.fake, fake_page("text/html", "a"));
    f.fake.now_ms = 7000;
    CHECK(mos_net_cookie_ingest(&f.jar, "example.com", true, "/", "old=1; Max-Age=5", 1000,
                                1000000));
    err = run_fetch(&f, "https://example.com/", 5000, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(!fake_has_substring(f.fake.seen_headers[0], "old=1"));

    fixture_init(&f);
    fake_add(&f.fake, fake_page("text/html", "a"));
    CHECK(mos_net_cookie_ingest(&f.jar, "example.com", true, "/", "s=1; Path=/", 1000,
                                1000000));
    mos_net_cookie_jar_clear(&f.jar);
    err = run_fetch(&f, "https://example.com/", 5000, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(!fake_has_substring(f.fake.seen_headers[0], "Cookie:"));
}

static void test_fetch_redirect_policy(void) {
    fixture_t f;
    /* Loop back to the initial URL. */
    fixture_init(&f);
    fake_response_t r = fake_page(NULL, NULL);
    r.status = 302;
    r.location = "https://a.example/2";
    fake_add(&f.fake, r);
    fake_response_t back = fake_page(NULL, NULL);
    back.status = 302;
    back.location = "https://a.example/start";
    fake_add(&f.fake, back);
    mos_net_err_t err = run_fetch(&f, "https://a.example/start", 20000, NULL);
    CHECK(err == MOS_NET_ERR_TOO_MANY_REDIRECTS);
    CHECK(f.fake.call_count == 2);
    CHECK(f.res.redirects == 1);
    CHECK_STR(f.res.final_url, "https://a.example/2");
    CHECK(f.res.status == 302);

    /* Redirect cap: at most MOS_NET_FETCH_MAX_REDIRECTS hops. */
    fixture_init(&f);
    for (int i = 0; i < MOS_NET_FETCH_MAX_REDIRECTS + 1; ++i) {
        fake_response_t hop = fake_page(NULL, NULL);
        hop.status = 302;
        char next[64];
        snprintf(next, sizeof(next), "https://a.example/r%d", i + 1);
        static char next_urls[MOS_NET_FETCH_MAX_REDIRECTS + 1][64];
        snprintf(next_urls[i], sizeof(next_urls[i]), "%s", next);
        hop.location = next_urls[i];
        fake_add(&f.fake, hop);
    }
    err = run_fetch(&f, "https://a.example/start", 20000, NULL);
    CHECK(err == MOS_NET_ERR_TOO_MANY_REDIRECTS);
    CHECK(f.fake.call_count == MOS_NET_FETCH_MAX_REDIRECTS + 1);
    CHECK(f.res.redirects == MOS_NET_FETCH_MAX_REDIRECTS);

    /* No public HTTPS -> HTTP downgrade; private HTTP keeps the existing policy. */
    fixture_init(&f);
    fake_response_t down = fake_page(NULL, NULL);
    down.status = 301;
    down.location = "http://example.com/x";
    fake_add(&f.fake, down);
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_DENIED);
    CHECK(f.fake.call_count == 1);
    CHECK(f.res.redirects == 0);

    fixture_init(&f);
    fake_response_t down_ftp = fake_page(NULL, NULL);
    down_ftp.status = 301;
    down_ftp.location = "ftp://example.com/x";
    fake_add(&f.fake, down_ftp);
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_DENIED);

    fixture_init(&f);
    fake_response_t priv = fake_page(NULL, NULL);
    priv.status = 302;
    priv.location = "http://192.168.1.5/x";
    fake_add(&f.fake, priv);
    fake_add(&f.fake, fake_page("text/html", "lan"));
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(f.res.redirects == 1);
    CHECK_STR(f.res.final_url, "http://192.168.1.5/x");

    /* Missing / malformed / oversized / duplicate Location. */
    fixture_init(&f);
    fake_response_t missing = fake_page(NULL, NULL);
    missing.status = 302;
    fake_add(&f.fake, missing);
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_HTTP);
    CHECK(f.res.status == 302 && f.res.redirects == 0);

    fixture_init(&f);
    fake_response_t userinfo = fake_page(NULL, NULL);
    userinfo.status = 302;
    userinfo.location = "https://user:pass@example.com/";
    fake_add(&f.fake, userinfo);
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_IO);
    CHECK(f.fake.call_count == 1);

    fixture_init(&f);
    fake_response_t crlf = fake_page(NULL, NULL);
    crlf.status = 302;
    crlf.location = "https://example.com/a\r\nX: y";
    fake_add(&f.fake, crlf);
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_IO);

    fixture_init(&f);
    fake_response_t far = fake_page(NULL, NULL);
    far.status = 302;
    char far_loc[MOS_NET_FETCH_URL_MAX + 32];
    memset(far_loc, 'a', sizeof(far_loc));
    strcpy(far_loc, "https://example.com/");
    size_t flen = strlen(far_loc);
    memset(far_loc + flen, 'a', sizeof(far_loc) - flen - 1);
    far_loc[sizeof(far_loc) - 1] = '\0';
    far.location = far_loc;
    fake_add(&f.fake, far);
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_IO);

    /* Initial URL policy: public http denied, malformed/UPPER scheme rules. */
    fixture_init(&f);
    fake_add(&f.fake, fake_page("text/html", "x"));
    err = run_fetch(&f, "http://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_DENIED);
    CHECK(f.fake.call_count == 0);
    CHECK(run_fetch(&f, "example.com/x", 20000, NULL) == MOS_NET_ERR_ARG);
    CHECK(run_fetch(&f, "ftp://example.com/x", 20000, NULL) == MOS_NET_ERR_DENIED);
    CHECK(run_fetch(&f, NULL, 20000, NULL) == MOS_NET_ERR_ARG);
    CHECK(run_fetch(&f, "https://example.com/a b", 20000, NULL) == MOS_NET_ERR_ARG);
}

static void test_fetch_status_and_content(void) {
    fixture_t f;
    fixture_init(&f);
    fake_response_t r = fake_page("text/html", "unauthorized");
    r.status = 401;
    fake_add(&f.fake, r);
    mos_net_err_t err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_AUTH);
    CHECK(f.res.status == 401 && f.sink.len == 0 && f.res.rx_bytes == 0);
    CHECK(f.res.content == MOS_NET_CONTENT_HTML);
    CHECK(f.res.error == MOS_NET_ERR_AUTH);

    fixture_init(&f);
    fake_add(&f.fake, (fake_response_t){.status = 403, .content_type = "text/html",
                                        .body = (const uint8_t*)"no", .body_len = 2});
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_AUTH && f.sink.len == 0);

    fixture_init(&f);
    fake_add(&f.fake, (fake_response_t){.status = 404, .content_type = "text/html"});
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_HTTP && f.res.status == 404);

    fixture_init(&f);
    fake_add(&f.fake, (fake_response_t){.status = 500, .content_type = "text/plain"});
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_HTTP && f.res.status == 500);

    fixture_init(&f);
    fake_add(&f.fake, fake_page("application/octet-stream", "binary"));
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_UNSUPPORTED_CONTENT);
    CHECK(f.res.status == 200 && f.res.content == MOS_NET_CONTENT_UNSUPPORTED);
    CHECK_STR(f.res.content_type, "application/octet-stream");
    CHECK(f.sink.len == 0);
    CHECK(f.res.error == MOS_NET_ERR_UNSUPPORTED_CONTENT);

    fixture_init(&f);
    fake_add(&f.fake, fake_page(NULL, "no header"));
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_UNSUPPORTED_CONTENT);
    CHECK(f.res.content == MOS_NET_CONTENT_NONE);
    CHECK_STR(f.res.content_type, "");
    CHECK(f.sink.len == 0);

    fixture_init(&f);
    fake_add(&f.fake, fake_page("", "empty header"));
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_UNSUPPORTED_CONTENT);
    CHECK(f.res.content == MOS_NET_CONTENT_UNSUPPORTED);
    CHECK_STR(f.res.content_type, "");
    CHECK(f.sink.len == 0);

    fixture_init(&f);
    fake_response_t gzip = fake_page("text/html", "compressed");
    gzip.content_encoding = "gzip";
    fake_add(&f.fake, gzip);
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_UNSUPPORTED_CONTENT);
    CHECK(f.res.content == MOS_NET_CONTENT_HTML);
    CHECK(f.sink.len == 0);

    fixture_init(&f);
    fake_response_t ident = fake_page("application/xhtml+xml", "<html/>");
    ident.content_encoding = "identity";
    fake_add(&f.fake, ident);
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(f.res.content == MOS_NET_CONTENT_XHTML);
    CHECK(f.sink.len == 7);

    fixture_init(&f);
    fake_add(&f.fake, fake_page("text/html\r\nX: y", "x"));
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_UNSUPPORTED_CONTENT);

    fixture_init(&f);
    char long_type[300];
    memset(long_type, 'a', sizeof(long_type) - 1);
    long_type[sizeof(long_type) - 1] = '\0';
    fake_add(&f.fake, fake_page(long_type, "x"));
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_UNSUPPORTED_CONTENT);
    CHECK(f.res.content == MOS_NET_CONTENT_UNSUPPORTED);

    /* Empty body with a supported type is a real success; the parser (11b/11c)
     * owns the "no readable text" message. */
    fixture_init(&f);
    fake_add(&f.fake, fake_page("text/html", ""));
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(f.res.rx_bytes == 0 && f.sink.len == 0);
}

static void test_fetch_caps(void) {
    fixture_t f;
    fixture_init(&f);
    fake_response_t big;
    memset(&big, 0, sizeof(big));
    big.status = 200;
    big.content_type = "text/plain";
    big.body_len = MOS_NET_FETCH_MAX_RESPONSE + 10;
    big.use_fill = true;
    big.fill = 'A';
    big.chunk_size = 512;
    fake_add(&f.fake, big);
    mos_net_err_t err = run_fetch(&f, "https://example.com/big", 60000, NULL);
    CHECK(err == MOS_NET_ERR_TOO_LARGE);
    CHECK(f.res.truncated);
    CHECK(f.res.rx_bytes == MOS_NET_FETCH_MAX_RESPONSE);
    CHECK(f.sink.len == MOS_NET_FETCH_MAX_RESPONSE && !f.sink.bad_total);
    CHECK(f.res.status == 200 && f.res.content == MOS_NET_CONTENT_TEXT);
    CHECK(g_sink_buf[0] == 'A' && g_sink_buf[MOS_NET_FETCH_MAX_RESPONSE - 1] == 'A');
    CHECK(f.fake.call_count == 1);
    CHECK(f.res.error == MOS_NET_ERR_TOO_LARGE);

    /* Exactly the cap is not truncated. */
    fixture_init(&f);
    fake_response_t exact;
    memset(&exact, 0, sizeof(exact));
    exact.status = 200;
    exact.content_type = "text/plain";
    exact.body_len = MOS_NET_FETCH_MAX_RESPONSE;
    exact.use_fill = true;
    exact.fill = 'B';
    exact.chunk_size = 1024;
    fake_add(&f.fake, exact);
    err = run_fetch(&f, "https://example.com/exact", 60000, NULL);
    CHECK(err == MOS_NET_OK);
    CHECK(!f.res.truncated);
    CHECK(f.res.rx_bytes == MOS_NET_FETCH_MAX_RESPONSE);
    CHECK(f.sink.len == MOS_NET_FETCH_MAX_RESPONSE);

    /* The device transport can hit its own equal cap first; the truncation
     * and error still surface. */
    fixture_init(&f);
    fake_response_t cap = exact;
    cap.error = MOS_NET_ERR_TOO_LARGE;
    cap.transport_truncated = true;
    fake_add(&f.fake, cap);
    err = run_fetch(&f, "https://example.com/captop", 60000, NULL);
    CHECK(err == MOS_NET_ERR_TOO_LARGE);
    CHECK(f.res.truncated);
    CHECK(f.res.rx_bytes == MOS_NET_FETCH_MAX_RESPONSE);

    /* A transport error after partial body data is never a success. */
    fixture_init(&f);
    fake_response_t partial = fake_page("text/html", "prefix");
    partial.error = MOS_NET_ERR_TIMEOUT;
    fake_add(&f.fake, partial);
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_TIMEOUT);
    CHECK(f.res.status == 200);
    CHECK(f.res.rx_bytes == 6 && f.sink.len == 6);
    CHECK(f.res.error == MOS_NET_ERR_TIMEOUT);
}

static void test_fetch_timeout_and_cancel(void) {
    fixture_t f;
    fixture_init(&f);
    fake_add(&f.fake, (fake_response_t){.error = MOS_NET_ERR_TIMEOUT, .error_only = true});
    mos_net_err_t err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_TIMEOUT);
    CHECK(f.res.status == 0 && f.res.rx_bytes == 0 && f.fake.call_count == 1);

    /* The whole-fetch budget is checked during a hop. */
    fixture_init(&f);
    fake_response_t slow = fake_page(NULL, NULL);
    slow.status = 200;
    slow.content_type = "text/html";
    slow.advance_ms = 30000;
    fake_add(&f.fake, slow);
    err = run_fetch(&f, "https://example.com/", 10000, NULL);
    CHECK(err == MOS_NET_ERR_TIMEOUT);

    /* Between redirect hops the budget stops a further request. */
    fixture_init(&f);
    fake_response_t hop = fake_page(NULL, NULL);
    hop.status = 302;
    hop.location = "/next";
    hop.advance_after_ms = 9000;
    fake_add(&f.fake, hop);
    fake_response_t hop2 = fake_page(NULL, NULL);
    hop2.status = 302;
    hop2.location = "/next2";
    hop2.advance_after_ms = 2000;
    fake_add(&f.fake, hop2);
    fake_add(&f.fake, fake_page("text/html", "never"));
    err = run_fetch(&f, "https://example.com/", 10000, NULL);
    CHECK(err == MOS_NET_ERR_TIMEOUT);
    CHECK(f.fake.call_count == 2);
    CHECK(f.res.redirects == 1);

    /* Success that finishes past the budget is reported as a timeout. */
    fixture_init(&f);
    fake_response_t late = fake_page("text/html", "late");
    late.advance_after_ms = 20000;
    fake_add(&f.fake, late);
    err = run_fetch(&f, "https://example.com/", 5000, NULL);
    CHECK(err == MOS_NET_ERR_TIMEOUT);
    CHECK(f.res.status == 200 && f.sink.len == 4);

    /* Cancel before the first hop: no transport call. */
    fixture_init(&f);
    mos_net_fetch_cancel_t cancel;
    mos_net_fetch_cancel_init(&cancel);
    mos_net_fetch_cancel(&cancel);
    fake_add(&f.fake, fake_page("text/html", "never"));
    err = run_fetch(&f, "https://example.com/", 20000, &cancel);
    CHECK(err == MOS_NET_ERR_CANCELLED);
    CHECK(f.fake.call_count == 0);
    CHECK(f.res.error == MOS_NET_ERR_CANCELLED);
    CHECK(f.res.final_url[0] != '\0');

    /* Cancel raised from another task while body chunks arrive. */
    fixture_init(&f);
    mos_net_fetch_cancel_t cancel2;
    mos_net_fetch_cancel_init(&cancel2);
    f.sink.cancel = &cancel2;
    f.sink.cancel_on_first = true;
    fake_response_t chunks = fake_page("text/html", "abcdef");
    chunks.chunk_size = 2;
    fake_add(&f.fake, chunks);
    err = run_fetch(&f, "https://example.com/", 20000, &cancel2);
    CHECK(err == MOS_NET_ERR_CANCELLED);
    CHECK(f.res.rx_bytes == 2);
    CHECK(f.res.error == MOS_NET_ERR_CANCELLED);

    /* Callback returning false without the token is ABORTED. */
    fixture_init(&f);
    fake_add(&f.fake, chunks);
    f.sink.fail_after = 2;
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_ABORTED);
    CHECK(f.res.rx_bytes == 2 && f.sink.len == 2);
    CHECK(f.res.error == MOS_NET_ERR_ABORTED);
}

static void test_fetch_transport_errors_and_limits(void) {
    static const mos_net_err_t errors[] = {
        MOS_NET_ERR_NO_WIFI, MOS_NET_ERR_DNS, MOS_NET_ERR_CONNECT,
        MOS_NET_ERR_TLS,     MOS_NET_ERR_STATE, MOS_NET_ERR_IO,
    };
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); ++i) {
        fixture_t f;
        fixture_init(&f);
        fake_add(&f.fake, (fake_response_t){.error = errors[i], .error_only = true});
        mos_net_err_t err = run_fetch(&f, "https://example.com/", 20000, NULL);
        CHECK(err == errors[i]);
        CHECK(f.res.error == errors[i]);
        CHECK(f.res.status == 0 && f.res.rx_bytes == 0);
        CHECK(f.fake.call_count == 1);
    }

    /* A transport claiming OK without delivering a status is a protocol error. */
    fixture_t f;
    fixture_init(&f);
    fake_add(&f.fake, (fake_response_t){.error = MOS_NET_OK, .error_only = true});
    mos_net_err_t err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_ERR_IO);

    /* The outgoing headers always fit the http header-blob limits. */
    fixture_init(&f);
    for (int i = 0; i < MOS_NET_COOKIE_MAX; ++i) {
        char cookie[300];
        char value[200];
        memset(value, 'v', sizeof(value) - 1);
        value[sizeof(value) - 1] = '\0';
        snprintf(cookie, sizeof(cookie), "n%d=%s; Path=/", i, value);
        CHECK(mos_net_cookie_ingest(&f.jar, "example.com", true, "/", cookie, 1000, 1000000));
    }
    fake_add(&f.fake, fake_page("text/html", "ok"));
    err = run_fetch(&f, "https://example.com/", 20000, NULL);
    CHECK(err == MOS_NET_OK);
    {
        const char* hdr = f.fake.seen_headers[0];
        const char* p = hdr;
        while (*p != '\0') {
            const char* eol = strchr(p, '\n');
            size_t line_len = eol != NULL ? (size_t)(eol - p) : strlen(p);
            CHECK(line_len <= 1024);
            if (eol == NULL) {
                break;
            }
            p = eol + 1;
        }
        CHECK(fake_has_substring(hdr, "Cookie: "));
    }

    /* Arg checks. */
    fixture_init(&f);
    CHECK(mos_net_fetch_run(NULL, &f.transport, "https://example.com/", 1000, NULL, NULL,
                            NULL, &f.res) == MOS_NET_ERR_ARG);
    CHECK(mos_net_fetch_run(&f.jar, NULL, "https://example.com/", 1000, NULL, NULL, NULL,
                            &f.res) == MOS_NET_ERR_ARG);
    CHECK(mos_net_fetch_run(&f.jar, &f.transport, NULL, 1000, NULL, NULL, NULL, &f.res) ==
          MOS_NET_ERR_ARG);
    /* out == NULL is allowed. */
    fixture_init(&f);
    fake_add(&f.fake, fake_page("text/html", "ok"));
    CHECK(mos_net_fetch_run(&f.jar, &f.transport, "https://example.com/", 5000, NULL,
                            NULL, NULL, NULL) == MOS_NET_OK);
    CHECK(f.fake.call_count == 1);
}

int main(void) {
    test_url_resolve();
    test_content_and_status();
    test_cookie_parse_date();
    test_cookie_jar();
    test_fetch_simple();
    test_fetch_redirects_and_cookies();
    test_fetch_redirect_policy();
    test_fetch_status_and_content();
    test_fetch_caps();
    test_fetch_timeout_and_cancel();
    test_fetch_transport_errors_and_limits();
    if (g_failures != 0) {
        printf("web fetch host tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("web fetch host tests: OK\n");
    return 0;
}
