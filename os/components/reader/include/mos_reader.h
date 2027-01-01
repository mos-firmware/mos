#pragma once
/* Native reader engine contract. Implemented by components/reader. */
#include <stdbool.h>
#include <stdint.h>
#include <lvgl.h>
#include "mos_reader_selection.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One rendered page, L8 (0 = black ink, 255 = paper). The pointer belongs to
 * the reader and stays valid until the next page render/open/close. */
typedef struct {
    const uint8_t* pixels;
    int width;
    int height;
} mos_reader_page_t;

/* A book found by the scan. Paths are absolute (/sdcard/...). */
typedef struct {
    char path[512];
    char title[128];
    char author[96];
} mos_reader_book_t;

/* Bring up the stock font pipeline (font_data partition, or the font pack on SD
 * when the table has none) and the SD access state. Idempotent. Returns false
 * while the card or font pack is missing; calling again later retries (at most
 * every two seconds), and mos_reader_error() says what to fix. */
bool mos_reader_init(void);
bool mos_reader_ready(void);

/* A stock reader font (MiSans, CJK-capable) for reader screens/chrome. NULL
 * when the font pack is unavailable. */
const lv_font_t* mos_reader_font(int size);

/* Override the font used for pagination and rendering on the next open.
 * Pass NULL to use the stock font selected by mos_reader_open. The caller
 * must keep the font and its fallback valid until the session closes, and
 * must not modify them while the session is open. */
void mos_reader_set_typeface(const lv_font_t* font);
/* Select an SD Noto strike on next open. set_typeface resets this choice. */
void mos_reader_set_noto(bool serif);
/* A single filename under the SD fonts directory, used on the next open. */
void mos_reader_set_vector_font(const char* name);
bool mos_reader_sd_font_failed(void);

/* Text viewport in pixels. Call before open or after a layout change; a change
 * while open re-paginates the current book. */
void mos_reader_set_viewport(int width, int height);
int mos_reader_viewport_width(void);
int mos_reader_viewport_height(void);

/* Open a .txt / .epub / .ebook. Unless a typeface override is set, font_size
 * selects the nearest available stock font. Restores the stock reading
 * position for this file when one exists. */
bool mos_reader_open(const char* path, int font_size);
void mos_reader_close(void);
bool mos_reader_is_open(void);

const char* mos_reader_title(void);
const char* mos_reader_author(void);
const char* mos_reader_chapter_title(void);
const char* mos_reader_error(void);
int mos_reader_progress_x10(void); /* 0..1000, -1 when unknown */
int mos_reader_chapter_index(void);
int mos_reader_chapter_count(void);
/* 1-based page number within the current reading chapter; -1 when unknown,
 * including while the book is still being laid out (see below). */
int mos_reader_current_page(void);

/* An open book first shows pages straight from its source; the whole book is
 * laid out in the background once the reader has been idle for a moment.
 * Until then page numbers are unknown and Back only reaches the pages turned
 * since opening. Call poll from the UI task every few hundred ms while a book
 * is open: it starts the layout when due and, when it finishes, switches to
 * it and returns true (the current page was re-rendered; show it again). */
bool mos_reader_layout_poll(void);
bool mos_reader_layout_ready(void);

/* Render the current page to an L8 raster. True when a page was produced. */
bool mos_reader_render(void);
bool mos_reader_page(mos_reader_page_t* out);
bool mos_reader_next_page(void);
bool mos_reader_prev_page(void);
bool mos_reader_has_next(void);
bool mos_reader_has_prev(void);
bool mos_reader_save_progress(void);

/* Put the reading position into the shell's reading-card settings
 * (reader.title/chapter/percent) and republish the runtime reading context. */
void mos_reader_publish_card(void);

/* Successful open/page/chapter/progress updates also publish the runtime
 * reading-context service (os/interfaces/mos_reading_context.h); close and
 * failure clear it. No selected quote is supplied by default (text selection
 * UI is P2-04; callers may use mos_reading_context_set_quote()). */

/* Recursively list supported books under root (e.g. /sdcard/metalio/e-ink/books).
 * For /sdcard only, list immediate EPUB files without recursion.
 * Returns the number written (up to max). */
int mos_reader_scan(const char* root, mos_reader_book_t* out, int max);

#define MOS_COVER_W 184
#define MOS_COVER_H 264
/* UI task only. Poll with an L8 destination of W*H bytes. Returns 0 while
 * decoding, 1 on success and -1 when the book needs a title tile. */
/* On completion also fills available embedded metadata, even without art. */
int mos_reader_cover(mos_reader_book_t* book, uint8_t* dest);

/* --- P2-04a selection + bounded exact position/navigation --------------- */

/* Hit-test a page-local pixel point (0,0 at the rendered page raster) against
 * the actual PageItem text/glyph layout used by the rasterizer (indent,
 * centering, justification/shrink, missing glyphs and layout-added trailing
 * hyphenation). On a word hit copy an owned snapshot into *out (word text,
 * highlight rect(s) in page coordinates, current chapter index and 1-based
 * page). Layout-hyphenated words are reconstructed across linked neighboring
 * PageItems on the current page only; selecting either fragment returns the
 * complete word and highlights both visible fragment boxes. If the full word
 * cannot be proven from the current page (missing continuation, page boundary,
 * mismatched anchors, fragment/byte limit or a page-leading line-start fragment
 * that may continue from before), *out is marked incomplete/truncated so
 * consumers suppress dictionary/card lookup. Literal source hyphens are kept
 * and never joined. Returns false on margins, image/empty cells, punctuation-
 * only hits or invalid args without modifying *out. */
bool mos_reader_select_word_at(int x, int y, mos_reader_selection_t* out);

/* Passage selection on the current page (long press, then drag). A text
 * position is one word on one rendered line of the current page: line index
 * and the word's byte span in that line. Positions are only valid for the
 * page (and layout) they came from. */
typedef struct {
    int32_t line;
    uint32_t start;
    uint32_t end;
} mos_reader_text_pos_t;

#define MOS_READER_PASSAGE_TEXT_MAX 1023u
#define MOS_READER_PASSAGE_MAX_LINES 40u

typedef struct {
    char text[MOS_READER_PASSAGE_TEXT_MAX + 1]; /* UTF-8, lines joined by spaces */
    mos_reader_selection_rect_t lines[MOS_READER_PASSAGE_MAX_LINES]; /* one box per line, page px */
    uint8_t line_count;
    bool truncated;
    int32_t chapter_index;
    int32_t page; /* mos_reader_current_page(): -1 until the book is laid out */
    mos_reader_text_pos_t from, to; /* in reading order */
} mos_reader_passage_t;

/* The word at page pixel (x, y). With nearest, a point between words or
 * lines snaps to the closest word (for dragging); otherwise it must hit one. */
bool mos_reader_word_pos_at(int x, int y, bool nearest, mos_reader_text_pos_t* out);
/* Everything from one word to another, inclusive, in either order. */
bool mos_reader_passage(mos_reader_text_pos_t a, mos_reader_text_pos_t b, mos_reader_passage_t* out);

/* Native reading-chapter index/count semantics match mos_reader_chapter_index()
 * and the P1-02 reading context. This index is a reading chapter, not
 * automatically an OPF spine / TOC index; use the TOC helpers below for TOC
 * identity. */
int mos_reader_toc_count(void);
int mos_reader_toc_index(void); /* current TOC entry, -1 when none */
/* Title (UTF-8, "" when out of range) and nesting depth (0 = top level) of
 * a TOC entry. The title stays valid until the next call or close. */
const char* mos_reader_toc_title(int index);
int mos_reader_toc_depth(int index);

/* Bounded exact seek. chapter_index: 0..chapter_count-1, or -1 = keep the
 * current reading chapter. page: 1-based page inside the target chapter, or
 * -1 = chapter start (ignored when quote is non-empty). quote: optional
 * exact UTF-8 passage searched only inside the target chapter (normalized
 * whitespace, layout hyphenation removed); ambiguity is explicit. Uses
 * BookSession navigation cursors/source preview anchors; never scans the
 * whole book or turns thousands of pages on the caller task. On any failure
 * (invalid/out-of-range/not-found/ambiguous/limit/unsupported/error) the
 * current chapter/page, rendered raster and reading context are unchanged.
 * On success the new page is rendered and card/context published. */
mos_reader_seek_status_t mos_reader_seek(int chapter_index, int page, const char* quote);
mos_reader_seek_status_t mos_reader_seek_chapter(int chapter_index);
/* Seek to a TOC entry (OPF/TOC identity) transactionally; preserves state on
 * invalid/out-of-range/missing/anchor failure. */
mos_reader_seek_status_t mos_reader_seek_toc(int toc_index);

#ifdef __cplusplus
}
#endif
