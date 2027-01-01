# Web HTML parser/model — link-aware, bounded (P2-11b)

_Status: parser/model implemented and host-tested in `os/components/reader/`.
The Web fetch is P2-11a (`docs/WEB-FETCH.md`); the Web UI, history, hooks and
link screens are P2-11c and are not in this slice._

The built-in Web needs readable text **plus tappable link targets** and image
`alt` text (no images, scripts or forms in v1; original browser proposal §
Resolved decisions 2). The stock Reader HTML parser emits text/image blocks
without link targets. This module is a separate, pure C parser/model adapted
from the Reader's text rules; the stock Reader/EPUB parser remains compiled
unchanged and keeps its existing behavior.

## Files

- `os/components/reader/include/web_html_parser.h` — model, statuses, parser
  API and the resolver callback contract.
- `os/components/reader/web_html_parser.c` — streaming parser + model writer.
  No heap, exceptions, ESP-IDF, LVGL or vendor headers.
- `os/components/reader/host_test/test_web_html_parser.c` — fixtures and bounds.
- `os/components/reader/host_test/run.sh` — runs the existing selection host
  tests and the new parser test.
- `os/components/reader/CMakeLists.txt` — adds the new C source beside the
  stock vendor sources. The vendor `html_content.cc` is **not** replaced.

## Model and API

`web_html_parser.h` is a C API (C++ callers can include it). The caller owns
all storage:

```c
static char text[MOS_WEB_HTML_TEXT_MAX];
static mos_web_html_block_t blocks[MOS_WEB_HTML_BLOCKS_MAX];
static mos_web_html_link_t links[MOS_WEB_HTML_LINKS_MAX];
static mos_web_html_span_t spans[MOS_WEB_HTML_SPANS_MAX];
mos_web_html_document_t doc;
mos_web_html_parser_t parser;           /* ~8.5 KiB; heap/PSRAM or worker stack */

mos_web_html_document_init(&doc, text, sizeof(text), blocks, 2048, links, 256,
                           spans, 4096);

mos_web_html_options_t opt = {
    .base_url = result.final_url,
    .resolve_link = resolve_for_web,    /* see below */
    .resolver_ctx = NULL,
};
mos_web_html_parser_init(&parser, &doc, &opt);

/* feed body chunks as the fetch delivers them, then: */
mos_web_html_parser_feed(&parser, bytes, len);
mos_web_html_parser_finish(&parser);
```

Capacities may be smaller than the macros (the parser obeys the supplied
caps); `NULL` arrays mean capacity 0. `init`/`feed`/`finish` are safe on
NULL/zero-length input; `finish` is idempotent. The parser has no globals and
one instance owns no other resources; do not share an instance between tasks.

### Document

- `text[]` is one packed UTF-8 arena; `text_len` is the bytes used.
- `blocks[]` in document order. A block is one paragraph/heading/list-item
  text run (inline tags join; block tags break). `text_offset/text_length`
  slice the arena. `heading_level` is 0 or 1..6. `flags` may combine
  `LIST_ITEM`, `LIST_ORDERED`, `QUOTE` (inside `blockquote`) and `PRE`.
  `list_depth` is the `ul`/`ol` nesting depth at block start.
- `links[]` in **document order**. `url` is the canonical absolute http/https
  target (empty unless status is OK). `status` is one of OK, DENIED, INVALID,
  TOO_LONG. `first_span/span_count` index the contiguous span entries for that
  link.
- `spans[]` in document order. A span is `block` + `text_offset` + `text_length`
  inside that block's UTF-8 text. Links never overlap: a malformed nested
  `<a>` implicitly closes the previous one. A link crossing a paragraph break
  gets one span per block and one link entry.
- `flags` is a bitmask of `TRUNCATED_INPUT` (more than the input cap was fed)
  and `TRUNCATED_OUTPUT` (text/block/link/span cap hit).

### Link hit-testing

`mos_web_html_link_at(&doc, block, byte_offset)` returns the ordered link index
whose span contains the UTF-8 byte offset, or `-1`. Offsets are 0-based from
the block's first byte; ends are exclusive. P2-11c maps rendered glyphs of a
block to its UTF-8 byte range and calls this (or scans `spans[]` itself for
rendered link boxes). This is byte-offset metadata, not pixel boxes: the Web
screens still own pagination/glyph layout and underline drawing.

Every link with visible text appears in `links[]` even when its target is
rejected; its text stays in the block, its spans stay hit-testable, `url` is
empty and `status` is non-OK. Anchors with no href, and anchors with no
visible text (including only empty markup), produce no link entry. `<a
name=...>` is ordinary text.

### Resolver (shared Web URL rules)

The parser does **not** embed URL rules. P2-11c must pass the shared resolver:

```c
static mos_web_html_link_status_t resolve_for_web(void* ctx, const char* base,
                                                  const char* href, char* out,
                                                  size_t cap) {
    (void)ctx;
    mos_net_err_t err = mos_net_fetch_resolve_link(base, href, out, cap);
    if (err == MOS_NET_OK) return MOS_WEB_HTML_LINK_OK;
    if (err == MOS_NET_ERR_DENIED) return MOS_WEB_HTML_LINK_DENIED;
    return MOS_WEB_HTML_LINK_INVALID;
}
```

- The parser calls it only for `<a href>` targets (never for `img src`, link
  headers, stylesheet URLs, etc.) and allocates a larger scratch output
  (`LINK_URL_MAX + HREF_MAX`) so a resolver can report a too-long target; the
  shared resolver still enforces its own 768-byte URL cap and returns
  `MOS_NET_ERR_ARG` for over-long/malformed results, which maps to INVALID.
- Relative paths, absolute URLs, protocol-relative (`//host/...`), root-relative
  (`/...`), query-only (`?...`) and fragment-only refs are all resolved by
  `mos_net_fetch_resolve_link` against the page's `final_url`. Fragments are
  stripped; non-http(s) schemes (`javascript:`, `data:`, `mailto:`, `ftp:`,
  etc.) and public plain HTTP are `DENIED`; malformed/control-bearing/userinfo
  URLs are `INVALID`.
- Parser-side defenses: href over `HREF_MAX` is `TOO_LONG` without calling the
  resolver; a resolver `OK` result is accepted only if it starts with
  `http://`/`https://`, has no control/space bytes and fits `LINK_URL_MAX`
  (otherwise INVALID/TOO_LONG), and a leftover fragment is stripped. A NULL
  resolver or missing/too-long base URL makes links INVALID.
- `<base href>` is **not** honored; links resolve against `final_url`.
- The resolver performs no fetch. The parser never performs network I/O.

## HTML rules (Reader-compatible text, Web-specific model)

- **Whitespace:** CR is dropped; LF/TAB become spaces; space runs collapse;
  spaces/newlines at block start/end are removed; `br` keeps a `\n` inside the
  block. `pre` preserves spaces/newlines. This matches the stock Reader's text
  normalization.
- **Entities:** `&amp; &lt; &gt; &quot; &apos; &nbsp;` plus common named
  entities (`mdash`, `ndash`, `hellip`, `copy`, `reg`, `trade`, quotes, etc.)
  and decimal/hex numeric references (UTF-8 encoded; invalid/surrogate/zero
  values become `?`). Unknown entities are kept literally. Unterminated
  entities at finish are emitted literally, as in the Reader parser. Surrounding
  ASCII whitespace is trimmed from `href` and `alt` values.
- **CDATA:** `<![CDATA[...]]>` is literal text (no tag/entity interpretation)
  and is not a link. Comments, doctypes/declarations and processing
  instructions are ignored.
- **Non-content containers** are skipped (their tags, text and links):
  `head` text, `script`, `style`, `title`, `textarea`, `template`,
  `svg`, `math`, `canvas`, `iframe`, `object`, `video`, `audio`, `form`,
  `select`, `option`, `optgroup`, `button`, `label`, `fieldset`, `legend`,
  `datalist`, `output`, `progress`, `meter`, `map`, `frameset`, `noframes`,
  `applet`. Raw skip is case-insensitive and bounded; an unclosed skip consumes
  the rest of that input safely. `<noscript>` is **kept** as text because the
  Web never runs scripts, so its fallback content is what a reader would see.
- **Images:** `<img>` (and `<image>`) emits its `alt` text as ordinary text at
  that point; `alt` is entity-decoded and whitespace-normalized. There is no
  image block, no image URL in the model and no fetch. `alt` inside a link is
  link text. Images without `alt` contribute nothing.
- **Blocks:** `p`, `div`, `section`, `article`, `header`, `footer`, `aside`,
  `nav`, `main`, table rows/cells, `figure`, `address`, etc. break blocks.
  `h1..h6` set `heading_level`; `li` sets `LIST_ITEM` (`LIST_ORDERED` for
  `ol`); `blockquote` sets `QUOTE`; `pre` sets `PRE`. `br` is an inline
  newline. Headings/lists/quote/pre are metadata for P2-11c styling; the
  parser does not render.
- **Malformed/truncated markup:** a bare `<` that does not start a tag
  (`< 3`, `a < b`) is literal text. An incomplete tag at EOF is dropped; an
  incomplete comment/script is skipped; an incomplete CDATA emits its prefix;
  an unclosed block closes at finish; an unclosed `<a>` finalizes its text and
  target; overlong tags are discarded at the next unquoted `>`. Nothing
  raises, throws or aborts.

## Limits and failure behavior

| limit | value | behavior when reached |
|---|---|---|
| input bytes | `MOS_WEB_HTML_INPUT_MAX` (1 MiB) | parse the prefix, ignore the rest, set `TRUNCATED_INPUT` |
| emitted text | `MOS_WEB_HTML_TEXT_MAX` (512 KiB) | stop at the cap, keep a consistent prefix, set `TRUNCATED_OUTPUT` |
| blocks | 2048 | same |
| links | 256 | same |
| spans | 4096 | same; spans are bounded defensively |
| href/alt scratch | 1024 bytes decoded | href -> `TOO_LONG`; alt truncated at a UTF-8 boundary |
| tag/comment scratch | 4096 bytes | tag dropped at `>` (content after it still parsed) |
| link target | 768 bytes incl. NUL | `TOO_LONG` / `INVALID` per resolver status |

When an output cap is hit the parser halts cleanly: no partial block/link/span
is published, `finish` still finalizes the current block, and
`TRUNCATED_OUTPUT` tells P2-11c to show a truncation notice. The fetch's own
`truncated`/`TOO_LARGE` result and the parser's flags are independent; both
describe a prefix. An empty/whitespace-only page yields `block_count == 0`
("no readable text" for P2-11c), not an error.

## Reader integration and P2-11c handoff

- The source is compiled into the reader component so Web can reuse the
  component without a new SDK/app ABI or new public app surface. The stock
  Reader still streams EPUB/HTML pages through vendor `html_content.cc`;
  `reader_engine.cpp` and the Reader screens are untouched. Existing Reader
  host tests still pass and native Reader/mReader behavior is not changed.
- Include `web_html_parser.h` and feed bytes from `mos_net_fetch_get()`'s data
  callback (or a stored prefix up to the fetch cap) into one parser. It must
  pass `result.final_url` and the resolver above. On `TOO_LARGE`/`truncated`,
  parse the delivered prefix and show a truncation notice; on empty/no-text
  show "no readable text". If Web becomes its own component, add `reader` to
  its `REQUIRES` to see the header.
- Physical document sizes with default caps are roughly: text 512 KiB, blocks
  ~24 KiB, links ~200 KiB, spans ~64 KiB, parser ~8.5 KiB (≈0.8 MiB total,
  suitable for PSRAM/heap). Passing smaller capacities reduces this; the
  parser never allocates.
- P2-11c owns the remaining work: Web entry/address/error/cancel screens,
  paginating these blocks with Reader-style metrics, mapping rendered glyph
  boxes to link spans, drawing underlines, the ordered Links menu (only
  `status == OK` openable; rejected links stay non-openable), Back/Forward,
  Reload-to-page-1 notice, history/bookmarks, worker task/cancel pacing and
  `mos_net_fetch_clear_cookies()` on exit.
- Not implemented here: readable-article extraction/scoring and chrome
  removal (`nav`/`header`/`footer` text is still emitted), charset
  detection/decoding beyond UTF-8 bytes (P2-11a does not decode charsets),
  `<base href>`, forms, scripts, frames, images, tables as tables (cells are
  blocks), CSS or JavaScript. Those are P2-11c or later-device decisions.

## Verification

Host tests (also run the existing Reader selection suites):

```sh
bash os/components/reader/host_test/run.sh
```

The
parser struct is 8592 bytes; default-cap document storage is about 0.8 MiB.
Fixtures cover text+links, adjacent/nested/cross-block links, entities/CDATA,
headings/lists/quote/pre, images with alt only, scripts/styles/forms/head
excluded, malformed/truncated markup, overlong tags, link statuses,
relative/absolute/protocol-relative/root-relative/query/fragment resolution via
the real shared resolver, rejected schemes, resolver validation, byte spans and
hit-testing, chunked streaming, and input/text/block/link caps.

Device/emulator and real-page link checks remain for P2-11c; the author did
not flash or change Web fetch/UI code.
