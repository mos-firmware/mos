/* Browser fetch ABI tests (web_fetch, web_fetch_cancel, web_resolve_link,
 * web_clear_session). The net adapter is faked in mos_abi_stubs.c. */

extern int g_web_fetch_calls, g_web_cancel_calls, g_web_clear_calls;
extern const struct mos_api* g_web_reenter_api;
extern int32_t g_web_reenter_rc;

static void web_result_init(mos_web_fetch_result_t* r) {
    memset(r, 0, sizeof(*r));
    r->struct_size = (uint32_t)sizeof(*r);
    r->version = MOS_WEB_FETCH_VERSION;
}

static char s_web_body[64];
static bool web_body_sink(void* ctx, const uint8_t* data, uint32_t len) {
    size_t* used = (size_t*)ctx;
    if (*used + len >= sizeof(s_web_body)) return false;
    memcpy(s_web_body + *used, data, len);
    *used += len;
    s_web_body[*used] = '\0';
    return true;
}

static void test_web_fetch(const char* sd) {
    make_app(sd, "webapp", "[\"net\"]");
    make_app(sd, "noweb", "[]");
    make_app(sd, "webapp2", "[\"net\"]");
    mos_abi_init();
    CHECK(mos_registry_scan() >= 3, "web apps missing");
    const struct mos_api* api = mos_abi_table();
    mos_web_fetch_result_t r;
    char link[128];

    /* No "net": no capability, every call denied, nothing reaches the net layer. */
    mos_abi_bind_app("noweb");
    CHECK((api->caps & MOS_CAP_WEB_FETCH) == 0, "web cap advertised without net");
    web_result_init(&r);
    CHECK(api->web_fetch(NULL, "https://example.com/", 0, 0, NULL, NULL, &r, sizeof(r)) ==
              MOS_ERR_DENIED, "web_fetch allowed without net");
    CHECK(api->web_resolve_link(NULL, "https://example.com/", "a", link, sizeof(link)) ==
              MOS_ERR_DENIED, "web_resolve_link allowed without net");
    CHECK(g_web_fetch_calls == 0, "denied fetch reached the net layer");
    mos_abi_release_app();
    CHECK(g_web_clear_calls == 0, "release cleared cookies for an app that never fetched");

    mos_abi_bind_app("webapp");
    CHECK((api->caps & MOS_CAP_WEB_FETCH) != 0, "MOS_CAP_WEB_FETCH missing with net");
    CHECK(MOS_HAS_FIELD(api, web_clear_session) && api->web_fetch && api->web_fetch_cancel &&
              api->web_resolve_link && api->web_clear_session, "web fields missing/NULL");

    /* Argument checks never reach the net layer. */
    web_result_init(&r);
    CHECK(api->web_fetch(NULL, "https://example.com/", 0, 0, NULL, NULL, &r, sizeof(r) - 4) ==
              MOS_ERR_INVALID, "short out_size accepted");
    CHECK(api->web_fetch(NULL, NULL, 0, 0, NULL, NULL, &r, sizeof(r)) == MOS_ERR_INVALID,
          "NULL url accepted");
    r.version = 99;
    CHECK(api->web_fetch(NULL, "https://example.com/", 0, 0, NULL, NULL, &r, sizeof(r)) ==
              MOS_ERR_UNSUPPORTED, "wrong version accepted");
    web_result_init(&r);
    CHECK(api->web_fetch(NULL, "https://example.com/", 0, MOS_WEB_FETCH_ALLOW_CSS, NULL, NULL,
                         &r, sizeof(r)) == MOS_ERR_UNSUPPORTED,
          "unimplemented ALLOW_CSS flag accepted");
    CHECK(g_web_fetch_calls == 0, "rejected fetch reached the net layer");

    /* A fetch fills the result, streams the body, and is exclusive. */
    size_t used = 0;
    web_result_init(&r);
    g_web_reenter_api = api;
    g_web_reenter_rc = 1;
    CHECK(api->web_fetch(NULL, "http://redirect.example/", 0, 0, web_body_sink, &used, &r,
                         sizeof(r)) == MOS_OK, "web_fetch failed");
    g_web_reenter_api = NULL;
    CHECK(r.status == 200 && r.redirects == 2 && r.content == MOS_WEB_CONTENT_HTML &&
              strcmp(r.final_url, "https://www.example.com/") == 0 && r.rx_bytes == 9 &&
              r.struct_size == sizeof(r) && r.version == MOS_WEB_FETCH_VERSION,
          "web_fetch result not filled");
    CHECK(strcmp(s_web_body, "<p>hi</p>") == 0, "web_fetch body not streamed");
    CHECK(g_web_reenter_rc == MOS_ERR_BUSY, "second concurrent web_fetch not BUSY");
    CHECK(g_web_clear_calls == 1, "first fetch by an app did not start from an empty jar");
    web_result_init(&r);
    CHECK(api->web_fetch(NULL, "https://example.com/fail", 0, 0, NULL, NULL, &r, sizeof(r)) ==
              MOS_ERR_IO && r.status == 404 && strcmp(r.error, "http-status") == 0,
          "failed fetch not reported, or still busy after the first");

    CHECK(api->web_resolve_link(NULL, "https://example.com/", "a", link, sizeof(link)) == MOS_OK &&
              strcmp(link, "https://example.com/a") == 0, "web_resolve_link failed");
    CHECK(api->web_resolve_link(NULL, "https://example.com/", "javascript:x", link,
                                sizeof(link)) == MOS_ERR_DENIED, "javascript: link not denied");
    CHECK(api->web_resolve_link(NULL, "https://example.com/", "a", link, 4) == MOS_ERR_INVALID,
          "over-long resolved link not INVALID");

    api->web_fetch_cancel(NULL);
    CHECK(g_web_cancel_calls == 1, "web_fetch_cancel not forwarded");
    CHECK(g_web_clear_calls == 1, "same app's second fetch cleared its own cookies");
    api->web_clear_session(NULL);
    CHECK(g_web_clear_calls == 2, "web_clear_session not forwarded");

    /* Releasing an app that fetched cancels and clears its session. */
    mos_abi_release_app();
    CHECK(g_web_cancel_calls == 2 && g_web_clear_calls == 3,
          "release did not cancel/clear the web session");
    CHECK((api->caps & MOS_CAP_WEB_FETCH) == 0, "web cap left after release");
    mos_abi_bind_app("webapp");
    mos_abi_release_app();
    CHECK(g_web_clear_calls == 3, "release cleared again for an app that did not fetch");

    /* Cookies never cross apps: another app's first fetch starts empty. */
    mos_abi_bind_app("webapp2");
    web_result_init(&r);
    CHECK(api->web_fetch(NULL, "https://example.com/", 0, 0, NULL, NULL, &r, sizeof(r)) == MOS_OK &&
              g_web_clear_calls == 4, "another app's fetch reused the previous app's jar");
    mos_abi_release_app();
}
