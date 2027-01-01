#pragma once
/* Native Reader word selection and bounded seek helpers (P2-04a).
 *
 * No LVGL/vendor/IDF types live here: pure UTF-8 word/geometry matching,
 * quote normalization and bounded-seek validation can be host tested directly.
 * The engine adapter builds glyph boxes from the real raster layout parameters
 * and calls these helpers; see os/components/reader/reader_selection.c.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_READER_SELECTION_WORD_MAX 127u
#define MOS_READER_SELECTION_MAX_RECTS 4u
#define MOS_READER_SELECTION_MAX_GLYPHS 512u
#define MOS_READER_SELECTION_MAX_FRAGMENTS 4u
#define MOS_READER_SEEK_QUOTE_MAX 256u
#define MOS_READER_SEEK_MAX_PAGES 64u

typedef struct {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
} mos_reader_selection_rect_t;

/* One rendered glyph placement (or missing-glyph cell) in page pixels. */
typedef struct {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
    uint32_t codepoint;
    uint32_t byte_start;
    uint32_t byte_end;
    bool missing;
} mos_reader_selection_glyph_t;

typedef struct {
    char word[MOS_READER_SELECTION_WORD_MAX + 1];
    mos_reader_selection_rect_t rects[MOS_READER_SELECTION_MAX_RECTS];
    uint8_t rect_count;
    bool truncated;
    /* True when a layout-hyphenated word could not be proven complete from
     * the current page (missing/mismatched continuation, chain/byte limit, or
     * a page-leading line-start fragment that may continue from before).
     * Consumers must suppress dictionary/card lookup on incomplete/truncated. */
    bool incomplete;
    int32_t chapter_index;
    int32_t page; /* 1-based page within the chapter, -1 unknown */
} mos_reader_selection_t;

/* PageItem metadata used by the pure hyphenation-join helper. text includes
 * any layout-added trailing '-' when hyphenated is true. */
typedef struct {
    const char* text;
    size_t len;
    bool hyphenated;
    bool text_kind;
    bool chapter_title;
    bool centered;
    bool para_indent;
    bool para_gap_before;
    uint32_t source_chapter;
    uint32_t source_block;
    uint32_t source_begin;
    uint32_t source_end;
} mos_reader_selection_item_t;

typedef struct {
    size_t item_index;
    size_t span_start;
    size_t span_end;
} mos_reader_selection_fragment_t;

typedef struct {
    mos_reader_selection_fragment_t fragments[MOS_READER_SELECTION_MAX_FRAGMENTS];
    size_t fragment_count;
    char word[MOS_READER_SELECTION_WORD_MAX + 1];
    bool truncated;
    bool incomplete;
} mos_reader_selection_chain_t;

typedef enum {
    MOS_READER_SEEK_OK = 0,
    MOS_READER_SEEK_INVALID_ARGUMENT = 1,
    MOS_READER_SEEK_OUT_OF_RANGE = 2,
    MOS_READER_SEEK_UNSUPPORTED = 3,
    MOS_READER_SEEK_NOT_FOUND = 4,
    MOS_READER_SEEK_AMBIGUOUS = 5,
    MOS_READER_SEEK_LIMIT = 6,
    MOS_READER_SEEK_ERROR = 7,
} mos_reader_seek_status_t;

/* Find the UTF-8 byte span [start,end) of the selectable word containing the
 * codepoint at byte_offset. Word letters/digits include non-ASCII codepoints
 * other than Unicode whitespace/punctuation; interior ASCII/curly apostrophes
 * and ASCII/Unicode hyphen/dash connectors are kept only between word letters.
 * When hyphenated_line is true a final '-' is a layout-added hyphen and is not
 * part of the word (tapping it selects the preceding word). Returns false for
 * empty/whitespace/punctuation-only/out-of-range hits. */
bool mos_reader_selection_word_span(const char* line, size_t line_len,
                                    bool hyphenated_line, size_t byte_offset,
                                    size_t* start_out, size_t* end_out);

/* Hit-test a page-local point against glyph boxes from one rendered line,
 * resolve the word, copy its UTF-8 text, and return one union highlight rect.
 * Bounds/misses/empty lines return false without modifying *out. */
bool mos_reader_selection_from_glyphs(const mos_reader_selection_glyph_t* glyphs,
                                      size_t count, const char* line,
                                      size_t line_len, bool hyphenated_line,
                                      int32_t x, int32_t y,
                                      mos_reader_selection_t* out);

/* Expand a selected word span across linked layout-hyphenated PageItems in the
 * current page only. Items link when the previous item is hyphenated, both are
 * non-title/non-centered text, same source chapter/block, and
 * prev.source_end == next.source_begin; right joins require no paragraph/title
 * boundary. Missing/mismatched continuation, >4 fragments or >word cap marks
 * incomplete/truncated. Literal source hyphens are not layout hyphens and are
 * never joined. */
bool mos_reader_selection_join_chain(const mos_reader_selection_item_t* items,
                                     size_t count, size_t item_index,
                                     size_t word_start, size_t word_end,
                                     mos_reader_selection_chain_t* out);

/* Append one rendered PageItem/text line to a normalized quote-search buffer:
 * collapses whitespace runs to one space, strips a layout-added trailing '-'
 * when hyphenated, and optionally separates lines. Returns false when the
 * output buffer would overflow (no partial write is relied upon). */
bool mos_reader_selection_append_normalized(char* dst, size_t* used, size_t cap,
                                            const char* text, bool hyphenated,
                                            bool separate);

/* Normalize a caller quote into dst (bounded) and count occurrences in
 * normalized haystack; returns min(count, 2). */
bool mos_reader_selection_normalize_quote(const char* quote, char* dst, size_t cap);
int mos_reader_selection_count_matches(const char* haystack, const char* needle);

/* Strict UTF-8 and length validation for optional seek quotes. NULL/"" are
 * valid (no quote); strings longer than MOS_READER_SEEK_QUOTE_MAX or invalid
 * UTF-8 are rejected. */
bool mos_reader_selection_quote_valid(const char* quote);

/* Validate a requested native reading-chapter index. */
mos_reader_seek_status_t mos_reader_selection_validate_chapter(int32_t chapter_index,
                                                                int32_t chapter_count);

#ifdef __cplusplus
}
#endif
