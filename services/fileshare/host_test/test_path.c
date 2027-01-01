/* Host tests for the file-server path logic (pure C, no ESP-IDF).
 * The HTTP surface and FatFS behaviour need the device. */
#include <stdio.h>
#include <string.h>

#include "fileshare_path.h"

static int g_fail;

static void check(bool ok, const char* what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        ++g_fail;
    } else {
        printf("ok: %s\n", what);
    }
}

static bool resolve_is(const char* in, const char* expect) {
    char out[256];
    if (fs_resolve("/sdcard", in, out, sizeof(out)) != 0) return expect == NULL;
    return expect != NULL && strcmp(out, expect) == 0;
}

int main(void) {
    char out[256];

    /* decode */
    check(fs_url_decode("/Books/My%20Book.epub", out, sizeof(out)) == 0 &&
              strcmp(out, "/Books/My Book.epub") == 0,
          "url decode space");
    check(fs_url_decode("a+b", out, sizeof(out)) == 0 && strcmp(out, "a b") == 0, "plus is space");
    check(fs_url_decode("bad%2", out, sizeof(out)) != 0, "truncated escape rejected");
    check(fs_url_decode("bad%zz", out, sizeof(out)) != 0, "non-hex escape rejected");
    check(fs_url_decode("nul%00byte", out, sizeof(out)) != 0, "NUL rejected");
    check(fs_url_decode("%01", out, sizeof(out)) != 0, "control byte rejected");

    /* names */
    check(fs_name_ok("Books") && fs_name_ok("a b.epub"), "ordinary names");
    check(!fs_name_ok("") && !fs_name_ok(".") && !fs_name_ok(".."), "empty/dot names rejected");
    check(!fs_name_ok("a/b") && !fs_name_ok("a\\b"), "separators rejected");
    check(!fs_name_ok("a\nb"), "control byte rejected");

    /* resolve */
    check(resolve_is("/", "/sdcard"), "root");
    check(resolve_is("", "/sdcard"), "empty is root");
    check(resolve_is("/Books/a.epub", "/sdcard/Books/a.epub"), "normal join");
    check(resolve_is("//Books///a.epub", "/sdcard/Books/a.epub"), "collapsed slashes");
    check(resolve_is("/Books/./a.epub", "/sdcard/Books/a.epub"), "dot dropped");
    check(resolve_is("/../etc/passwd", NULL), "parent traversal rejected");
    check(resolve_is("/Books/../../x", NULL), "nested traversal rejected");
    check(resolve_is("Books/x", NULL), "relative path rejected");
    check(fs_resolve("/sdcard", "/Books/a.epub", out, 8) != 0, "short output buffer rejected");
    {
        char deep[260];
        memset(deep, 'a', sizeof(deep));
        deep[0] = '/';
        deep[sizeof(deep) - 1] = '\0';
        check(fs_resolve("/sdcard", deep, out, sizeof(out)) != 0, "over-long component rejected");
    }

    /* json */
    check(fs_json_escape("plain", out, sizeof(out)) > 0 && strcmp(out, "\"plain\"") == 0, "json plain");
    check(fs_json_escape("a\"b", out, sizeof(out)) > 0 && strcmp(out, "\"a\\\"b\"") == 0, "json quote");
    check(fs_json_escape("a\\b", out, sizeof(out)) > 0 && strcmp(out, "\"a\\\\b\"") == 0, "json backslash");
    check(fs_json_escape("\x01", out, sizeof(out)) > 0 && strcmp(out, "\"\\u0001\"") == 0, "json control");
    {
        char big[64];
        memset(big, 'x', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';
        char small[12];
        fs_json_escape(big, small, sizeof(small));
        check(small[0] == '"' && small[strlen(small) - 1] == '"', "json truncation keeps quotes");
    }

    /* relative */
    fs_relative("/sdcard", "/sdcard/Books/a.epub", out, sizeof(out));
    check(strcmp(out, "/Books/a.epub") == 0, "relative path");
    fs_relative("/sdcard", "/sdcard", out, sizeof(out));
    check(strcmp(out, "/") == 0, "relative root");
    fs_relative("/sdcard", "/other/x", out, sizeof(out));
    check(strcmp(out, "/other/x") == 0, "relative fallback");

    if (g_fail != 0) {
        printf("%d failure(s)\n", g_fail);
        return 1;
    }
    printf("all file-server path tests passed\n");
    return 0;
}
