/* Pure host tests for hyphenated word reconstruction (P2-04a join follow-up).
 * Build: cc -Wall -Wextra -Werror -I os/interfaces \
 *        os/components/reader/reader_selection.c \
 *        os/components/reader/host_test/test_reader_selection_join.c -o /tmp/test_reader_selection_join
 */
#include <stdio.h>
#include <string.h>

#include "mos_reader_selection.h"

static int fails;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++fails; } } while (0)

static mos_reader_selection_item_t item(const char* text, bool hyphenated, bool text_kind,
                                        bool title, bool centered, bool para_indent,
                                        bool para_gap, uint32_t block,
                                        uint32_t begin, uint32_t end) {
    mos_reader_selection_item_t it;
    memset(&it, 0, sizeof(it));
    it.text = text;
    it.len = strlen(text);
    it.hyphenated = hyphenated;
    it.text_kind = text_kind;
    it.chapter_title = title;
    it.centered = centered;
    it.para_indent = para_indent;
    it.para_gap_before = para_gap;
    it.source_chapter = 0;
    it.source_block = block;
    it.source_begin = begin;
    it.source_end = end;
    return it;
}

static void test_join_linked_both_directions(void) {
    mos_reader_selection_item_t its[2];
    its[0] = item("A well exam-", true, true, false, false, false, false, 2,
                  (uint32_t)strlen("A well exam") + 4, (uint32_t)strlen("A well exam") + 4 + 4);
    /* Source anchors: prefix end == continuation begin. */
    its[0].source_begin = 10;
    its[0].source_end = 14;
    its[1] = item("ple and more", false, true, false, false, false, false, 2, 14, 26);
    mos_reader_selection_chain_t ch;
    CHECK(mos_reader_selection_join_chain(its, 2, 0, 7, 11, &ch));
    CHECK(!ch.incomplete && !ch.truncated);
    CHECK(strcmp(ch.word, "example") == 0);
    CHECK(ch.fragment_count == 2);
    CHECK(ch.fragments[0].item_index == 0 && ch.fragments[0].span_start == 7 &&
          ch.fragments[0].span_end == 11);
    CHECK(ch.fragments[1].item_index == 1 && ch.fragments[1].span_start == 0 &&
          ch.fragments[1].span_end == 3);

    /* Selecting the continuation fragment joins back to the prefix. */
    CHECK(mos_reader_selection_join_chain(its, 2, 1, 0, 3, &ch));
    CHECK(!ch.incomplete && strcmp(ch.word, "example") == 0 &&
          ch.fragment_count == 2 && ch.fragments[0].item_index == 0);

    /* Selecting a later word on the continuation line does not join left. */
    CHECK(mos_reader_selection_join_chain(its, 2, 1, 8, 12, &ch));
    CHECK(strncmp(ch.word, "more", 4) == 0 && ch.fragment_count == 1 && !ch.incomplete);
}

static void test_literal_hyphen_not_joined(void) {
    mos_reader_selection_item_t its[2];
    /* Known paragraph start: this tests literal hyphens independently from
     * the intentionally conservative unknown previous-page boundary rule. */
    its[0] = item("well-known", false, true, false, false, false, false, 1, 0, 10);
    its[1] = item("word", false, true, false, false, false, false, 1, 10, 14);
    mos_reader_selection_chain_t ch;
    CHECK(mos_reader_selection_join_chain(its, 2, 0, 0, 10, &ch));
    CHECK(strcmp(ch.word, "well-known") == 0 && ch.fragment_count == 1 && !ch.incomplete);
}

static void test_missing_mismatch_and_boundaries(void) {
    mos_reader_selection_item_t its[3];
    mos_reader_selection_chain_t ch;
    /* Prefix at end of page: no continuation item -> incomplete, never lookup. */
    its[0] = item("intro ", false, true, false, false, false, false, 1, 0, 6);
    its[1] = item("exam-", true, true, false, false, false, false, 1, 6, 10);
    CHECK(mos_reader_selection_join_chain(its, 2, 1, 0, 4, &ch));
    CHECK(strcmp(ch.word, "exam") == 0 && ch.incomplete && ch.fragment_count == 1);

    /* Next item title/centered/paragraph boundary never joins. */
    its[2] = item("ple", false, true, true, false, false, false, 1, 10, 13);
    CHECK(mos_reader_selection_join_chain(its, 3, 1, 0, 4, &ch));
    CHECK(strcmp(ch.word, "exam") == 0 && ch.incomplete && ch.fragment_count == 1);

    its[2] = item("ple", false, true, false, false, false, false, 1, 11, 14);
    CHECK(mos_reader_selection_join_chain(its, 3, 1, 0, 4, &ch));
    CHECK(strcmp(ch.word, "exam") == 0 && ch.incomplete && ch.fragment_count == 1);

    its[2] = item("ple", false, true, false, false, false, false, 2, 10, 13);
    CHECK(mos_reader_selection_join_chain(its, 3, 1, 0, 4, &ch));
    CHECK(strcmp(ch.word, "exam") == 0 && ch.incomplete && ch.fragment_count == 1);

    /* Image item in between breaks linkage. */
    its[2] = item("", false, false, false, false, false, false, 1, 10, 11);
    CHECK(mos_reader_selection_join_chain(its, 3, 1, 0, 4, &ch));
    CHECK(strcmp(ch.word, "exam") == 0 && ch.incomplete);
}

static void test_live_preview_unanchored(void) {
    const uint32_t un = UINT32_MAX;
    mos_reader_selection_item_t its[3];
    its[0] = item("intro ", false, true, false, false, false, false, un, 0, 0);
    its[1] = item("exam-", true, true, false, false, false, false, un, 0, 0);
    its[2] = item("ple rest", false, true, false, false, false, false, un, 0, 0);
    mos_reader_selection_chain_t ch;
    CHECK(mos_reader_selection_join_chain(its, 3, 1, 0, 4, &ch));
    CHECK(!ch.incomplete && strcmp(ch.word, "example") == 0 && ch.fragment_count == 2);
    CHECK(mos_reader_selection_join_chain(its, 3, 2, 0, 3, &ch));
    CHECK(!ch.incomplete && strcmp(ch.word, "example") == 0 && ch.fragment_count == 2);

    /* Paragraph-indented next line is not a continuation. */
    its[2].para_indent = true;
    CHECK(mos_reader_selection_join_chain(its, 3, 1, 0, 4, &ch));
    CHECK(strcmp(ch.word, "exam") == 0 && ch.incomplete && ch.fragment_count == 1);
}

static void test_page_leading_and_limits(void) {
    mos_reader_selection_item_t its[7];
    mos_reader_selection_chain_t ch;
    its[0] = item("ple rest", false, true, false, false, false, false, 1, 44, 50);
    CHECK(mos_reader_selection_join_chain(its, 1, 0, 0, 3, &ch));
    CHECK(strcmp(ch.word, "ple") == 0 && ch.incomplete);
    its[0].para_indent = true;
    CHECK(mos_reader_selection_join_chain(its, 1, 0, 0, 3, &ch));
    CHECK(strcmp(ch.word, "ple") == 0 && !ch.incomplete);

    /* More than max fragments marks incomplete instead of fabricating. */
    static const char* texts[7] = {"a-", "b-", "c-", "d-", "e-", "f-", "g"};
    for (int i = 0; i < 7; ++i) {
        its[i] = item(texts[i], i < 6, true, false, false, false, false, 3,
                      (uint32_t)(i * 1), (uint32_t)(i + 1));
    }
    CHECK(mos_reader_selection_join_chain(its, 7, 0, 0, 1, &ch));
    CHECK(ch.incomplete && ch.fragment_count == MOS_READER_SELECTION_MAX_FRAGMENTS);
    CHECK(strcmp(ch.word, "abcd") == 0);

    /* Long fragments hit byte cap with truncated + boundary-safe bytes. */
#define JOIN_CHUNK "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
    mos_reader_selection_item_t lim[3];
    lim[0] = item(JOIN_CHUNK "-", true, true, false, false, false, false, 4, 0, 52);
    lim[1] = item(JOIN_CHUNK "-", true, true, false, false, false, false, 4, 52, 104);
    lim[2] = item(JOIN_CHUNK, false, true, false, false, false, false, 4, 104, 156);
    CHECK(mos_reader_selection_join_chain(lim, 3, 0, 0, 52, &ch));
    CHECK(ch.truncated && !ch.incomplete);
    CHECK(strlen(ch.word) == MOS_READER_SELECTION_WORD_MAX);
    CHECK(ch.fragment_count == 3);
#undef JOIN_CHUNK
}

int main(void) {
    test_join_linked_both_directions();
    test_literal_hyphen_not_joined();
    test_missing_mismatch_and_boundaries();
    test_live_preview_unanchored();
    test_page_leading_and_limits();
    if (fails == 0) printf("reader_selection_join host test: PASS\n");
    else printf("reader_selection_join host test: %d failure(s)\n", fails);
    return fails ? 1 : 0;
}
