# mReader highlights & annotations (design, 2026-12-21)

Status: design agreed; H1 (phrase selection) not yet implemented. Only the
tentative on-press highlight visual feedback has shipped (word rects render
before dictionary lookup).

## Core principle

- **Highlight on press is tentative.** Pressing/dragging shows which word/phrase
  is selected (visual feedback) but does not persist anything. The user must
  explicitly choose "Highlight" (or "Annotate") to save it permanently.
- A word highlight may also carry a definition (existing vocab flow).
- A phrase highlight has no definition, but may carry an annotation/note.

## Storage (shared Notes/Vault notebook)

One folder per book, under `user/notes/`:

```
user/notes/
  <BookTitle>/
    highlights.md          <- master list of every highlight for this book
    ch3-p12-<slug>.md      <- annotation file, only when annotated
```

- **`highlights.md`** is the single master file per book: every highlight
  (passage + chapter/page + link) lives here. Avoids file explosion.
- **Annotation files** are created only when the user adds a note; `highlights.md`
  links to them via wiki links (`[[ch3-p12-...]]`), so Vault backlinks connect
  passage <-> note.
- "Just highlight" appends a passage entry to `highlights.md` (no extra file).
- "Annotate" also creates the linked annotation file and opens it in Notes.
- Each entry carries frontmatter: `type: highlight`, `book`, `chapter`, `page`,
  `quote`, `created`. Enables filtering/search across books in Notes/Vault.
- "See all highlights" for one book = open its `highlights.md`; across books =
  Notes/Vault search/filter on `type: highlight` or browse per-book folders.

## Reader UX

- Long-press a word -> tentative highlight rects appear immediately; popup
  shows definition (when available) + actions: Highlight, Annotate, Make
  flashcard, Save quote, Dismiss.
- Drag from the initial word -> expands selection word-by-word into a phrase;
  popup switches to "no definition" mode but keeps Highlight/Annotate/Save quote.
- Inverted (black-on-white) rendering for the selected span on the page.
- "Highlights" entry in the reading menu -> lists this book's highlights
  (quote + chapter/page); tap seeks to the passage.
- Quick comment: one-line note appended to the book's `highlights.md` entry
  without opening Notes.
- Open Notes from reader via existing intent handoff (RETURN_TO_ORIGIN keeps
  the exact page/selection). Split/swap multi-pane view is a future shell track.

## Phased plan

1. H1 - Phrase selection + drag (engine + shell). Foundation.
2. H2 - Highlight capture (Highlight/Annotate -> highlights.md + linked note).
3. H3 - In-page persistence (render highlights on reopen).
4. H4 - Highlights list in reader menu + seek.
5. H5 - Notes app "Highlights" filter/view (separate owner/package).
6. Font sizes - regenerate trimmed font pack with larger sizes (resolution/dpi).

## Covers (future work, not in this feature)

Goal: library cards show the book's cover image with the title underneath,
instead of a text-only list.

Why deferred: there is no cover API in the reader engine. `mos_reader.h` exposes
only path/title/author; the vendor reader does not expose cover extraction either.
Implementing it means a new engine capability plus thumbnail caching.

Proposed approach:
1. Engine: add `bool mos_reader_cover(const char* path, uint8_t** out_pixels,
   int* out_w, int* out_h)` that opens the EPUB, reads the OPF manifest to find
   the cover item ( `<meta name="cover" content="..."/>` or the first image in
   the spine), decodes the image (JPEG/PNG) into an L8 or RGB565 buffer, and
   returns it. Cache the decoded thumbnail on SD as
   `/sdcard/user/books/.covers/<slug>.bin` (or in the book's folder) so reopen
   is instant and offline.
2. Shell: in library_show(), render each row as a card: cover image (scaled to
   ~120x180) on top, title (and author) below. Fall back to a placeholder tile
   when no cover / decode failure.
3. Memory: decode into PSRAM (MALLOC_CAP_SPIRAM); keep only the current page of
   covers in memory; reuse the image cache drop discipline used for pages.
4. Limits: cap thumbnail size (e.g. 200x300), skip books without covers, never
   block the UI thread on decode (do it in a worker or on first open).

Dependencies: image decode library (vendor has JPEG/PNG decoders? check
vendor/components or esp_image). May need a new component. Memory budget review
required (PSRAM). Device testing for decode time on large EPUBs.

## Open items

- Folder name convention final sign-off (currently `<BookTitle>/`).
- File naming for annotation files: `ch{chapter}-p{page}-{slug}.md` + numeric
  suffix on collision.
- Whether "Highlight" auto-creates silently (default) vs opens editor.
- Font pipeline: confirm MiSans TTF path on Linux and larger sizes.