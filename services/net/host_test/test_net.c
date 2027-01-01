/* Host tests for the net component's pure logic (no ESP-IDF, no network):
 * header-blob parsing, URL parsing/policy, log redaction.
 * Run with host_test/run.sh (on Linux, plain cc). */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "mos_net.h"
#include "mos_net_internal.h"
#include "mos_net_route_policy.h"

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

static void test_headers_parse(void) {
    mos_net_hdr_t headers[8];
    int count = mos_net_headers_parse("Host: example\r\nX-A: 1\r\n\r\nX-B:two\n", headers, 8);
    CHECK(count == 3);
    CHECK(headers[0].name_len == 4 && strncmp(headers[0].name, "Host", 4) == 0);
    CHECK(headers[0].value_len == 7 && strncmp(headers[0].value, "example", 7) == 0);
    CHECK(headers[1].value_len == 1 && headers[1].value[0] == '1');
    CHECK(headers[2].value_len == 3 && strncmp(headers[2].value, "two", 3) == 0);

    /* surrounding blanks in the value are trimmed, not in the name */
    count = mos_net_headers_parse("  A:   spaced  \r\n", headers, 8);
    CHECK(count == -1); /* leading blank in a header name is invalid */
    count = mos_net_headers_parse("A  :   spaced  \r\n", headers, 8);
    CHECK(count == 1);
    CHECK(headers[0].name_len == 1 && headers[0].value_len == 6);

    CHECK(mos_net_headers_parse("", headers, 8) == 0);
    CHECK(mos_net_headers_parse("NoColon\r\n", headers, 8) == -1);
    CHECK(mos_net_headers_parse("A:\r\n", headers, 8) == 1);
    CHECK(headers[0].value_len == 0);
    CHECK(mos_net_headers_parse("A: b\r\nC: d\r\n", headers, 1) == -1);
}

static void test_url_parse(void) {
    mos_net_url_t url;
    CHECK(mos_net_url_parse("https://example.com", &url));
    CHECK(url.https && url.port == 443);
    CHECK_STR(url.host, "example.com");
    CHECK_STR(url.path, "/");

    CHECK(mos_net_url_parse("http://192.168.1.5:8080/x?y=1", &url));
    CHECK(!url.https && url.port == 8080);
    CHECK_STR(url.host, "192.168.1.5");
    CHECK_STR(url.path, "/x?y=1");

    CHECK(mos_net_url_parse("https://[::1]:8443/a", &url));
    CHECK_STR(url.host, "::1");
    CHECK(url.port == 8443);

    CHECK(mos_net_url_parse("https://example.com?q=1", &url));
    CHECK_STR(url.path, "/?q=1");

    CHECK(!mos_net_url_parse("https://user:pass@example.com/", &url));
    CHECK(!mos_net_url_parse("https://example.com:99999/", &url));
    CHECK(!mos_net_url_parse("ftp://example.com/", &url));
    CHECK(!mos_net_url_parse("example.com/path", &url));
    CHECK(!mos_net_url_parse(NULL, &url));
}

static void test_url_policy(void) {
    CHECK(mos_net_host_is_private("127.0.0.1"));
    CHECK(mos_net_host_is_private("10.4.5.6"));
    CHECK(mos_net_host_is_private("172.16.0.1"));
    CHECK(!mos_net_host_is_private("172.32.0.1"));
    CHECK(mos_net_host_is_private("192.168.1.115"));
    CHECK(mos_net_host_is_private("169.254.1.1"));
    CHECK(!mos_net_host_is_private("8.8.8.8"));
    CHECK(!mos_net_host_is_private("example.com"));
    CHECK(mos_net_host_is_private("localhost"));
    CHECK(mos_net_host_is_private("mos.localhost"));
    CHECK(mos_net_host_is_private("::1"));
    CHECK(mos_net_host_is_private("fd00::1"));

    CHECK(mos_net_url_allowed("https://opencode.example.com/api"));
    CHECK(mos_net_url_allowed("http://192.168.1.115:4096/api"));
    CHECK(!mos_net_url_allowed("http://opencode.example.com/api"));
    CHECK(!mos_net_url_allowed("http://8.8.8.8/"));
}

static void test_redact_headers(void) {
    char out[512];
    const char* blob =
        "Authorization: Bearer abc.def.ghi\r\n"
        "CF-Access-Client-Secret: s3cret-value\r\n"
        "CF-Access-Client-Id: 0123456789abcdef.access\r\n"
        "Cookie: session=xyz\r\n"
        "X-Trace: 42\r\n";
    mos_net_redact_headers(blob, out, sizeof(out));
    CHECK(strstr(out, "Authorization: REDACTED") != NULL);
    CHECK(strstr(out, "CF-Access-Client-Secret: REDACTED") != NULL);
    CHECK(strstr(out, "Cookie: REDACTED") != NULL);
    CHECK(strstr(out, "s3cret-value") == NULL);
    CHECK(strstr(out, "abc.def.ghi") == NULL);
    CHECK(strstr(out, "session=xyz") == NULL);
    CHECK(strstr(out, "X-Trace: 42") != NULL);
    /* The client id is an identifier, not a credential: it stays visible so a
     * failure can be traced to a token. */
    CHECK(strstr(out, "0123456789abcdef.access") != NULL);

    /* A token inside an unknown header is still redacted. */
    mos_net_redact_headers("X-Custom: tskey-auth-k1234567890\r\n", out, sizeof(out));
    CHECK(strstr(out, "REDACTED") != NULL);
    CHECK(strstr(out, "k1234567890") == NULL);

    /* Truncation must stay a valid C string. */
    char tiny[16];
    mos_net_redact_headers(blob, tiny, sizeof(tiny));
    CHECK(strlen(tiny) < sizeof(tiny));
}

static void test_redact_url(void) {
    char out[256];
    mos_net_redact_url("https://user:pass@example.com/a?token=abc&x=1", out, sizeof(out));
    CHECK_STR(out, "https://REDACTED@example.com/a?token=REDACTED&x=1");

    mos_net_redact_url("https://example.com/?k=tskey-auth-abc123", out, sizeof(out));
    CHECK(strstr(out, "REDACTED") != NULL);
    CHECK(strstr(out, "abc123") == NULL);

    mos_net_redact_url(
        "https://example.com/s?access_token=eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxIn0.sig", out,
        sizeof(out));
    CHECK(strstr(out, "eyJ") == NULL);

    mos_net_redact_url("https://example.com/plain?page=2", out, sizeof(out));
    CHECK_STR(out, "https://example.com/plain?page=2");

    /* Userinfo is redacted without a query or fragment too. */
    mos_net_redact_url("https://user:pass@example.com/a", out, sizeof(out));
    CHECK_STR(out, "https://REDACTED@example.com/a");
    mos_net_redact_url("https://user:pass@example.com/a#top", out, sizeof(out));
    CHECK_STR(out, "https://REDACTED@example.com/a#top");

    /* A "://" that only appears inside the query is not an authority. */
    mos_net_redact_url("/go?u=https://x.org", out, sizeof(out));
    CHECK_STR(out, "/go?u=https://x.org");

    mos_net_redact_url(NULL, out, sizeof(out));
    CHECK_STR(out, "");
}

static void test_scan_merge(void) {
    mos_net_wifi_ap_t out[4];
    mos_net_scan_hit_t hits[] = {
        /* a mesh: same SSID from two BSSIDs, the second one stronger */
        {"Home", -70, 1, MOS_NET_WIFI_AUTH_WPA2},
        {"Cafe", -55, 6, MOS_NET_WIFI_AUTH_OPEN},
        {"Home", -48, 11, MOS_NET_WIFI_AUTH_WPA2},
        /* hidden APs report an empty SSID (or a NULL from a stub) */
        {"", -40, 3, MOS_NET_WIFI_AUTH_WPA2},
        {NULL, -40, 3, MOS_NET_WIFI_AUTH_WPA2},
        {"Neighbour", -82, 1, MOS_NET_WIFI_AUTH_WPA3},
    };
    int n = mos_net_scan_merge(hits, sizeof(hits) / sizeof(hits[0]), out, 4);
    CHECK(n == 3);
    /* Home was seen twice; the stronger copy both wins and moves to the top. */
    CHECK_STR(out[0].ssid, "Home");
    CHECK(out[0].rssi == -48 && out[0].channel == 11);
    CHECK_STR(out[1].ssid, "Cafe");
    CHECK(out[1].rssi == -55 && out[1].auth == MOS_NET_WIFI_AUTH_OPEN);
    CHECK_STR(out[2].ssid, "Neighbour");
    CHECK(out[2].auth == MOS_NET_WIFI_AUTH_WPA3);

    /* The cap keeps the strongest, even when the weak one arrives first. */
    mos_net_scan_hit_t many[] = {
        {"A", -90, 1, 0}, {"B", -60, 1, 0}, {"C", -30, 1, 0}, {"D", -80, 1, 0},
    };
    n = mos_net_scan_merge(many, 4, out, 2);
    CHECK(n == 2);
    CHECK_STR(out[0].ssid, "C");
    CHECK_STR(out[1].ssid, "B");

    /* A 32-byte name fills the field without a terminator in the driver. */
    mos_net_scan_hit_t full[] = {{"0123456789abcdef0123456789abcdefX", -50, 1, 0}};
    n = mos_net_scan_merge(full, 1, out, 4);
    CHECK(n == 1);
    CHECK_STR(out[0].ssid, "0123456789abcdef0123456789abcdef");

    /* Nothing usable, and a zero cap. */
    CHECK(mos_net_scan_merge(hits, 2, out, 0) == 0);
    CHECK(mos_net_scan_merge(NULL, 0, out, 4) == 0);
}

static void test_route_policy(void) {
    /* auto: Wi-Fi wins while connected, cellular is the fallback. */
    CHECK(mos_net_policy_route(MOS_NET_MODE_AUTO, true, true) == MOS_NET_LINK_WIFI);
    CHECK(mos_net_policy_route(MOS_NET_MODE_AUTO, false, true) == MOS_NET_LINK_CELLULAR);
    CHECK(mos_net_policy_route(MOS_NET_MODE_AUTO, false, false) == MOS_NET_LINK_NONE);

    /* Wi-Fi-only mode never routes over cellular, even when cell is up (no-SIM
     * fallback does not leak through in the wrong mode). */
    CHECK(mos_net_policy_route(MOS_NET_MODE_WIFI, true, true) == MOS_NET_LINK_WIFI);
    CHECK(mos_net_policy_route(MOS_NET_MODE_WIFI, false, true) == MOS_NET_LINK_NONE);

    /* Cellular mode ignores Wi-Fi and has no route until the modem link is up. */
    CHECK(mos_net_policy_route(MOS_NET_MODE_CELLULAR, true, false) == MOS_NET_LINK_NONE);
    CHECK(mos_net_policy_route(MOS_NET_MODE_CELLULAR, true, true) == MOS_NET_LINK_CELLULAR);

    /* Unsupported hardware: cellular mode refused, Wi-Fi/auto still allowed. */
    CHECK(!mos_net_policy_mode_allowed(MOS_NET_MODE_CELLULAR, MOS_CELL_PRESENCE_ABSENT));
    CHECK(mos_net_policy_mode_allowed(MOS_NET_MODE_CELLULAR, MOS_CELL_PRESENCE_UNKNOWN));
    CHECK(mos_net_policy_mode_allowed(MOS_NET_MODE_CELLULAR, MOS_CELL_PRESENCE_PRESENT));
    CHECK(mos_net_policy_mode_allowed(MOS_NET_MODE_AUTO, MOS_CELL_PRESENCE_ABSENT));
    CHECK(mos_net_policy_mode_allowed(MOS_NET_MODE_WIFI, MOS_CELL_PRESENCE_ABSENT));
    CHECK(!mos_net_policy_mode_allowed((mos_net_mode_t)9, MOS_CELL_PRESENCE_PRESENT));

    /* Applying modes: wifi stops + CFUN=0; absent hardware is never started. */
    CHECK(mos_net_policy_cell_cmd(MOS_NET_MODE_WIFI, MOS_CELL_PRESENCE_PRESENT) ==
          MOS_NET_CELL_STOP);
    CHECK(mos_net_policy_cell_cmd(MOS_NET_MODE_WIFI, MOS_CELL_PRESENCE_ABSENT) ==
          MOS_NET_CELL_STOP);
    CHECK(mos_net_policy_cell_cmd(MOS_NET_MODE_AUTO, MOS_CELL_PRESENCE_ABSENT) ==
          MOS_NET_CELL_NONE);
    CHECK(mos_net_policy_cell_cmd(MOS_NET_MODE_AUTO, MOS_CELL_PRESENCE_PRESENT) ==
          MOS_NET_CELL_START);
    CHECK(mos_net_policy_cell_cmd(MOS_NET_MODE_AUTO, MOS_CELL_PRESENCE_UNKNOWN) ==
          MOS_NET_CELL_START);
    CHECK(mos_net_policy_cell_cmd(MOS_NET_MODE_CELLULAR, MOS_CELL_PRESENCE_ABSENT) ==
          MOS_NET_CELL_NONE);
    CHECK(mos_net_policy_cell_cmd(MOS_NET_MODE_CELLULAR, MOS_CELL_PRESENCE_PRESENT) ==
          MOS_NET_CELL_START);

    CHECK(mos_net_policy_connect_wifi(MOS_NET_MODE_AUTO));
    CHECK(mos_net_policy_connect_wifi(MOS_NET_MODE_WIFI));
    CHECK(!mos_net_policy_connect_wifi(MOS_NET_MODE_CELLULAR));
}

int main(void) {
    test_headers_parse();
    test_url_parse();
    test_url_policy();
    test_redact_headers();
    test_redact_url();
    test_scan_merge();
    test_route_policy();
    if (g_failures != 0) {
        printf("net host tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("net host tests: OK\n");
    return 0;
}
