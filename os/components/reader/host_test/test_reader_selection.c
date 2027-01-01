/* Pure host tests for native Reader selection helpers (P2-04a).
 * Build: cc -Wall -Wextra -Werror -I os/interfaces \
 *        os/components/reader/reader_selection.c \
 *        os/components/reader/host_test/test_reader_selection.c -o /tmp/test_reader_selection
 */
#include <stdio.h>
#include <string.h>

#include "mos_reader_selection.h"

static int fails;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++fails; } } while (0)

static void test_word_span(void) {
    size_t s = 0, e = 0;
    const char* line = "A well-known dog's tale, end.";
    CHECK(mos_reader_selection_word_span(line, strlen(line), false, 3, &s, &e)); /* w */
    CHECK(s == 2 && e == 12 && strncmp(line + s, "well-known", 10) == 0);
    CHECK(mos_reader_selection_word_span(line, strlen(line), false, 7, &s, &e)); /* hyphen */
    CHECK(s == 2 && e == 12);
    const char* dog = strstr(line, "dog's");
    size_t dog_off = (size_t)(dog - line);
    CHECK(mos_reader_selection_word_span(line, strlen(line), false, dog_off, &s, &e));
    CHECK(s == dog_off && e == dog_off + 5 && strncmp(line + s, "dog's", 5) == 0);
    CHECK(mos_reader_selection_word_span(line, strlen(line), false, dog_off + 3, &s, &e));
    CHECK(s == dog_off && e == dog_off + 5);
    CHECK(!mos_reader_selection_word_span(line, strlen(line), false, dog_off + 5, &s, &e)); /* space after word */
    CHECK(!mos_reader_selection_word_span(line, strlen(line), false, 1, &s, &e)); /* actual space */
    CHECK(mos_reader_selection_word_span(line, strlen(line), false, 0, &s, &e));
    CHECK(s == 0 && e == 1); /* initial A is a word */
    CHECK(!mos_reader_selection_word_span(line, strlen(line), false, (size_t)(strchr(line, ',') - line), &s, &e));
    CHECK(!mos_reader_selection_word_span(line, strlen(line), false, strlen(line), &s, &e));
    CHECK(!mos_reader_selection_word_span("", 0, false, 0, &s, &e));
    CHECK(!mos_reader_selection_word_span("...", 3, false, 1, &s, &e));

    const char* curly = "don\xE2\x80\x99" "t stop"; /* don’t */
    CHECK(mos_reader_selection_word_span(curly, strlen(curly), false, 0, &s, &e));
    CHECK(s == 0 && e == 7);
    CHECK(mos_reader_selection_word_span(curly, strlen(curly), false, 4, &s, &e)); /* apostrophe */
    CHECK(s == 0 && e == 7);

    const char* cjk = "\xE9\x98\x85\xE8\xAF\xBB"; /* 阅读 */
    CHECK(mos_reader_selection_word_span(cjk, strlen(cjk), false, 0, &s, &e));
    CHECK(s == 0 && e == 6);

    const char* hyph = "exam-";
    CHECK(mos_reader_selection_word_span(hyph, strlen(hyph), true, 0, &s, &e));
    CHECK(s == 0 && e == 4);
    CHECK(mos_reader_selection_word_span(hyph, strlen(hyph), true, 4, &s, &e)); /* hyphen */
    CHECK(s == 0 && e == 4);
    CHECK(!mos_reader_selection_word_span(hyph, strlen(hyph), false, 4, &s, &e));

    const char* quoted = "'word'";
    CHECK(mos_reader_selection_word_span(quoted, strlen(quoted), false, 1, &s, &e));
    CHECK(s == 1 && e == 5);
}

static void glyph_dog(mos_reader_selection_glyph_t g[3]) {
    const uint32_t cps[3] = {'d', 'o', 'g'};
    for (int i = 0; i < 3; ++i) {
        g[i].x = 10 + i * 10;
        g[i].y = 5;
        g[i].w = 10;
        g[i].h = 20;
        g[i].codepoint = cps[i];
        g[i].byte_start = (uint32_t)i;
        g[i].byte_end = (uint32_t)(i + 1);
        g[i].missing = false;
    }
}

static void test_glyphs(void) {
    mos_reader_selection_glyph_t g[4];
    glyph_dog(g);
    mos_reader_selection_t out;
    memset(&out, 0, sizeof(out));
    CHECK(!mos_reader_selection_from_glyphs(g, 3, "dog", 3, false, 4, 5, &out));
    CHECK(!mos_reader_selection_from_glyphs(g, 3, "dog", 3, false, 10, 4, &out));
    CHECK(!mos_reader_selection_from_glyphs(g, 3, "dog", 3, false, 40, 10, &out));
    CHECK(mos_reader_selection_from_glyphs(g, 3, "dog", 3, false, 22, 10, &out));
    CHECK(strcmp(out.word, "dog") == 0);
    CHECK(out.rect_count == 1 && out.rects[0].x == 10 && out.rects[0].y == 5 &&
          out.rects[0].w == 30 && out.rects[0].h == 20);
    CHECK(!out.truncated);

    /* Hyphenated layout: trailing '-' is excluded from word and rect. */
    g[3] = g[2];
    g[3].x = 40;
    g[3].w = 6;
    g[3].codepoint = '-';
    g[3].byte_start = 3;
    g[3].byte_end = 4;
    CHECK(mos_reader_selection_from_glyphs(g, 4, "dog-", 4, true, 42, 10, &out));
    CHECK(strcmp(out.word, "dog") == 0);
    CHECK(out.rects[0].x == 10 && out.rects[0].w == 30);

    /* Punctuation glyph is not part of the word and misses when hit. */
    g[3].codepoint = ',';
    CHECK(!mos_reader_selection_from_glyphs(g, 4, "dog,", 4, false, 42, 10, &out));
    CHECK(mos_reader_selection_from_glyphs(g, 4, "dog,", 4, false, 12, 10, &out));
    CHECK(strcmp(out.word, "dog") == 0 && out.rects[0].w == 30);

    /* UTF-8 byte spans and truncation flag. */
    const char* utf = "\xE9\x98\x85\xE8\xAF\xBB!";
    mos_reader_selection_glyph_t u[3] = {{0}};
    for (int i = 0; i < 2; ++i) {
        u[i].x = 20 + i * 20;
        u[i].y = 30;
        u[i].w = 20;
        u[i].h = 20;
        u[i].codepoint = i == 0 ? 0x9605 : 0x8BFB;
        u[i].byte_start = (uint32_t)(i * 3);
        u[i].byte_end = (uint32_t)(i * 3 + 3);
    }
    u[2].x = 60;
    u[2].y = 30;
    u[2].w = 8;
    u[2].h = 20;
    u[2].codepoint = '!';
    u[2].byte_start = 6;
    u[2].byte_end = 7;
    CHECK(mos_reader_selection_from_glyphs(u, 3, utf, strlen(utf), false, 25, 35, &out));
    CHECK(strcmp(out.word, "\xE9\x98\x85\xE8\xAF\xBB") == 0);
    CHECK(!mos_reader_selection_from_glyphs(u, 3, utf, strlen(utf), false, 62, 35, &out));
    CHECK(!mos_reader_selection_from_glyphs(NULL, 0, "dog", 3, false, 12, 10, &out));
}

static void test_quotes_and_seek_validation(void) {
    char norm[512];
    CHECK(mos_reader_selection_normalize_quote("  Section 1,\n\t paragraph 1.  ",
                                               norm, sizeof(norm)));
    CHECK(strcmp(norm, "Section 1, paragraph 1.") == 0);
    CHECK(mos_reader_selection_count_matches("a dog and a dog", "dog") == 2);
    CHECK(mos_reader_selection_count_matches("a dog and a cat", "dog") == 1);
    CHECK(mos_reader_selection_count_matches("a dog and a cat", "bird") == 0);
    CHECK(mos_reader_selection_count_matches("aaa", "aa") == 2);

    char buf[128] = {0};
    size_t used = 0;
    CHECK(mos_reader_selection_append_normalized(buf, &used, sizeof(buf), "hy-", true, false));
    CHECK(mos_reader_selection_append_normalized(buf, &used, sizeof(buf), "phen word", false, false));
    CHECK(strcmp(buf, "hyphen word") == 0);
    used = 0;
    buf[0] = '\0';
    CHECK(mos_reader_selection_append_normalized(buf, &used, sizeof(buf), "hello ", false, false));
    CHECK(mos_reader_selection_append_normalized(buf, &used, sizeof(buf), "world", false, true));
    CHECK(strcmp(buf, "hello world") == 0);
    char tiny[5] = {0};
    used = 0;
    CHECK(!mos_reader_selection_append_normalized(tiny, &used, sizeof(tiny), "abcdef", false, false));

    CHECK(mos_reader_selection_quote_valid(NULL));
    CHECK(mos_reader_selection_quote_valid(""));
    CHECK(mos_reader_selection_quote_valid("caf\xC3\xA9"));
    CHECK(!mos_reader_selection_quote_valid("\xFF"));
    CHECK(!mos_reader_selection_quote_valid("\xC0\xAF"));
    char too_long[MOS_READER_SEEK_QUOTE_MAX + 8];
    memset(too_long, 'a', sizeof(too_long) - 1);
    too_long[sizeof(too_long) - 1] = '\0';
    CHECK(!mos_reader_selection_quote_valid(too_long));

    CHECK(mos_reader_selection_validate_chapter(-1, 10) == MOS_READER_SEEK_OK);
    CHECK(mos_reader_selection_validate_chapter(0, 10) == MOS_READER_SEEK_OK);
    CHECK(mos_reader_selection_validate_chapter(9, 10) == MOS_READER_SEEK_OK);
    CHECK(mos_reader_selection_validate_chapter(10, 10) == MOS_READER_SEEK_OUT_OF_RANGE);
    CHECK(mos_reader_selection_validate_chapter(-2, 10) == MOS_READER_SEEK_INVALID_ARGUMENT);
    CHECK(mos_reader_selection_validate_chapter(0, 0) == MOS_READER_SEEK_OUT_OF_RANGE);
}

int main(void) {
    test_word_span();
    test_glyphs();
    test_quotes_and_seek_validation();
    if (fails == 0) printf("reader_selection host test: PASS\n");
    else printf("reader_selection host test: %d failure(s)\n", fails);
    return fails ? 1 : 0;
}
