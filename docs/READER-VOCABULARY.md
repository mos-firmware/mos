# mReader vocabulary and exact-position contract (P2-04a)

_2026-12-16. Slice of P2-04 for the native mReader: real raster word
selection/highlight, offline definition popup, typed flashcard draft handoff,
and bounded exact position/TOC seek. Full P2-04 Notes/voice/read-along UI stays
P2-04b behind its own cards. No apps/SDK/runtime/dictionary-service edits._

## Public engine interface (`os/components/reader/include/mos_reader.h`)

```c
bool mos_reader_select_word_at(int x, int y, mos_reader_selection_t* out);
int  mos_reader_toc_count(void);
int  mos_reader_toc_index(void); /* -1 when no TOC/current mapping */
mos_reader_seek_status_t mos_reader_seek(int chapter_index, int page, const char* quote);
mos_reader_seek_status_t mos_reader_seek_chapter(int chapter_index);
mos_reader_seek_status_t mos_reader_seek_toc(int toc_index);
```

`mos_reader_selection_t` and pure helpers live in
`os/interfaces/mos_reader_selection.h` + `os/components/reader/reader_selection.c`
(no LVGL/IDF types).

### Word selection / geometry

- `mos_reader_select_word_at` hit-tests page-local coordinates against the
  **current rendered PageItem text** with the same layout loop as
  `RasterPageTextToL8`: `MakeTextLineLayout`, `MakeTextLineSpacing`
  shrink/justify offsets, `TextSpacingState`/`TextLineSpacing::Offset`,
  paragraph indent (`ParaIndentPadPx`), centered/heading offsets and
  layout-added trailing hyphenation. No proportional coordinate guesses, no
  OCR, no vendor edits.
- Glyph cells carry byte spans + codepoints; pure helpers resolve the word
  boundary: UTF-8 decoding, ASCII/Unicode apostrophes and hyphens only between
  letters, trailing layout hyphen excluded (tapping the hyphen selects the
  preceding word), punctuation/whitespace/margin/image/missing-only cells miss.
  Non-ASCII word runs are selectable and produce an explicit unsupported local
  definition result.
- Output is an owned snapshot: bounded UTF-8 word (127 bytes, boundary-truncated
  with `truncated` flag), highlight rects for the visible word fragment(s) (cap
  4), current chapter index and 1-based page. Missing/margins/outside returns
  false and leaves `*out` untouched.
- **Layout-hyphenation join:** when `PageItem.hyphenated` marks a layout-added
  trailing `-`, linked neighboring text PageItems on the current page are
  reconstructed (same source chapter/block with `prev.source_end ==
  next.source_begin`; live-preview TXT uses immediate non-indented
  continuation). Selecting either prefix or continuation fragment returns the
  complete word and highlights both visible fragment boxes (rect cap 4).
  Literal source hyphens such as `well-known` stay inside one word and are never
  joined. Titles/centered lines/images/paragraph boundaries/mismatched anchors
  do not join. Missing continuation at the end of a page, fragment/byte limits,
  or a page-leading line-start word that may continue from the previous page
  marks `incomplete`/`truncated`; the shell then suppresses dictionary lookup
  and Make flashcard and shows an explicit status instead of defining a partial
  word. No page turn or book scan is performed for a long press.

### Exact seek and chapter semantics

- `chapter_index` in `mos_reader_seek` is the **native reading-chapter index**
  matching `mos_reader_chapter_index()` and P1-02 `chapter_index`; it is not
  automatically an OPF spine/TOC index. `mos_reader_toc_count/index` and
  `mos_reader_seek_toc` expose TOC identity separately for read-along mappings.
- Uses `BookSession` navigation cursors only; target state is committed only
  after validation/render succeeds. On `INVALID_ARGUMENT`, `OUT_OF_RANGE`,
  `UNSUPPORTED`, `NOT_FOUND`, `AMBIGUOUS`, `LIMIT` or `ERROR`, the current
  chapter/page, L1 raster, widget state and P1-02 context are unchanged.
- While the vendor structure is still pending (current mOS open path), chapter
  seek uses `CreateNavigationCursor(kRefresh)` + `BeginLiveRelayout` source
  anchor (or `kToc` for EBOOK TOC) into `PrepareNavigation(kRefresh)`, then
  `CommitNavigation`. Full-structure mode uses bounded progress navigation
  (<=11 cursor probes) and verifies chapter identity. TXT has one native
  chapter (`0`); other indexes are out of range.
- `page` is 1-based page in the chapter or `-1` for chapter start (ignored when
  `quote` is present). Page advance is bounded to 64 pages.
- `quote` (<=256 bytes, valid UTF-8) is searched only inside the target
  chapter, bounded to 64 rendered pages, with normalized whitespace and
  layout-added trailing hyphens removed. Zero matches -> `NOT_FOUND`; more than
  one -> `AMBIGUOUS`; chapter longer than the 64-page bound -> `LIMIT` (never
  scans the whole book or turns thousands of pages on the UI callback).
- TOC seek validates range, prepares via `kToc` cursor and verifies
  `CurrentTocIndex()` before committing.

## Shell behavior (`os/components/shell/shell_reader.c`, `mos_shell.c`)

- **Gesture:** long-press on the page layer selects/highlights the rendered word
  and opens an overlay legend popup over the same page. The long press marks
  the gesture consumed; release does not turn the page or open the reading
  menu. Existing left/right page taps, center menu, typography, Home/Back/wake
  behavior remain unchanged. Back closes the popup before menu/back.
- **Popup:** shows selected word, part of speech/source, first local definition
  or an explicit status for `NOT_FOUND`, `UNSUPPORTED` (including non-ASCII),
  `MISSING`, `CORRUPT`, `RESOURCE`, `ERROR`, `INVALID_ARGUMENT`, empty results
  and truncation. Lookup is synchronous local `mos_dictionary_lookup`; no
  network wait. Owned dictionary results are copied and freed immediately.
  Dismiss/backdrop/Back clears selection + highlight + popup while preserving
  chapter/page/raster.
- **P1-02 quote:** on selection `mos_reading_context_set_quote(word)` publishes
  the selected quote. Dismiss/page/book/typography/close/failure clears it
  (engine page/context publish also clears stale quote on position change).
- **Make flashcard:** visible-button action submits a native
  `MOS_INTENT_CREATE_FLASHCARD` (`word`, `definition`, suggested deck
  `"Vocabulary"`, optional owned P1-02 `source` snapshot including quote) via
  `mos_intents_submit_native("reader", ...)`. No Flashcards private data is
  read or written. Queue/validation/busy failure leaves popup/book/page intact.
  Missing/old/unavailable/failed handler returns through the explicit
  `shell_reader` return snapshot (book path, chapter/page, scalar selection
  state — no LVGL pointers) and rebuilds the same selection/popup and quote.
- **Explicit navigation vs handler return:** Home, Settings and explicit
  Open-other-app abandon any pending Reader return, discard the stale scalar
  return snapshot, clear the active route so completion cannot reopen Reader,
  and cancel a queued native `"reader"` request before dispatch (Home stays
  Home; Settings/explicit Open stay at the chosen destination). Ordinary
  handler Back and a handler that finishes then calls exit/runtime close keep
  the return active and reopen the exact captured Reader page/selection.
  Intent dispatch's own `open_app_now` launch sets an internal flag so it does
  not abandon its own route. A later explicit open-book request also discards a
  stale return snapshot before opening/seeking.
- **Open-book intent:** `mos_shell.c` no longer returns the temporary
  UNSUPPORTED branch for chapter/quote; it passes quote through
  `mos_shell_reader_request_open(path, chapter, quote)` and
  `mos_shell_reader_intent_open_book`. If Reader is already reading, seek is
  transactional in place; if not, open succeeds only when the requested book
  and position are actually applied (library screen/failed seek returns false).
  An invalid/missing/ambiguous/out-of-range request preserves current reading
  state and reports an explicit failure.
- **Cleanup:** page turn, book open/close, typography change, menu Library,
  Home/close and failure clear selection/popup/owned result and stale LVGL
  pointers; no animations or new timers are added. Large intent/context
  buffers are static/off the UI task stack.

## Limits and known gaps

- Selection word 127 bytes; 1 highlight rect per word fragment (cap 4); 512
  glyphs/line; fragment chain cap 4; quote 256 bytes; chapter quote/page scan
  bound 64 pages. Incomplete/truncated selections never invoke dictionary or
  flashcard creation. Cross-page hyphenation continuation cannot be fetched
  (no page turns for long press); the prefix at a page end is marked incomplete
  and a page-leading continuation-style fragment is conservatively incomplete.
- Pending-structure preview still exposes P1-02 page as current vendor page
  index (preview pages are re-anchored; page may read 1). Chapter/TOC index and
  source-anchor restoration are the accurate position seam.
- Full P2-04 Notes quote capture/voice-note/read-along UI remains P2-04b.
  Flashcards editable handler/Save/Cancel stays P2-22; real journey P3-12.
- Shell preview harness currently does not compile `shell_reader.c` (stubs it);
  adding a reader vocabulary preview stage requires harness/CMake support. Emulator diagnostic covers the real flow.

## Tests

Pure host selection/geometry/UTF-8/quote/validation test:

```sh
cc -Wall -Wextra -Werror -I os/interfaces \
   os/components/reader/reader_selection.c \
   os/components/reader/host_test/test_reader_selection.c \
   -o /tmp/test_reader_selection && /tmp/test_reader_selection
```

Reader emulator diagnostic (`-DMOS_READER_AUTOTEST=ON`, fresh emulator SD only;
never flash it) exercises actual engine word selection, seed popup `dog`, dismiss
same hash/context+quote clear, Make flashcard draft fields, unavailable/failed
handler restore of page/selection/quote, chapter/quote seek success/failure/
ambiguity/immutability, and keeps all existing typography/Home/wake/library
checks intact.

Device touch/popup latency and long-press feel are not measured here.
