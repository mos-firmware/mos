# Public reading context (P1-02)

_2026-12-16. Native mReader reads a book; Notes, Audiobooks, Files, Calendar,
Voice Notes and later integrations can query one bounded snapshot of the
current reading context through the public append-only app ABI. Publisher hooks
are in `os/interfaces/mos_reading_context.h`; the runtime store and identity
helper are in `os/components/runtime/mos_reading_context.c`. This document is
the exact contract._

## 1. Public ABI field and capability

`struct mos_api` (`sdk/include/mos_api.h`) has one appended field at the very
END, after `text_area_ex` (never inside the audio group and never before
`text_area_ex`):

```c
mos_result_t (*reading_context_get)(void* host, mos_reading_context_t* out, uint32_t out_size);
```

- Capability bit: `MOS_CAP_READING_CONTEXT = 1ull << 14`, appended after
  `MOS_CAP_SECRETS` (bit 13).
- Required manifest permission: `"user-read"` or `"user-write"` (write implies
  read through `mos_user_access()`). This is the least existing permission:
  the snapshot can include a currently selected private passage (`quote`). No
  new manifest permission name is invented.
- The host advertises `MOS_CAP_READING_CONTEXT` only for an app holding one of
  those permissions. Both the permission and the advertised cap are required;
  otherwise the call returns `MOS_ERR_DENIED` and logs
  `operation=reading_context stage=permission result=denied`.
- An older host has no field: an app MUST check `MOS_HAS_FIELD(api,
  reading_context_get)` and non-NULL before calling, and keep its fallback.
  A host that does not support it leaves the pointer NULL and must not clear
  the cap incorrectly; see the consumer example in §8.

## 2. Snapshot layout, bounds and units

`mos_reading_context_t` contains only scalar fields and fixed NUL-terminated
UTF-8 arrays; every returned string is copied into the caller's struct. There
are no pointers into app, reader-engine or publisher lifetime.

| field | type / cap | units and meaning |
|---|---|---|
| `struct_size` | `uint32_t` | input: caller sets `sizeof(mos_reading_context_t)`; output: same value |
| `version` | `uint32_t` | input/output: `MOS_READING_CONTEXT_VERSION` (`1`) |
| `flags` | `uint32_t` | `MOS_READING_CTX_*` bits below |
| `revision` | `uint32_t` | runtime change counter; increases whenever the observable snapshot changes (32-bit, compare `!=`; do not assume no wrap over very long uptimes) |
| `chapter_index` | `int32_t` | 0-based native reading-chapter index (`0` is the first chapter); `-1` when unknown while active |
| `page` | `int32_t` | 1-based page ordinal within the current reading chapter (`1` is the first page); `-1` when unknown while active. Not a global whole-book page number |
| `percent_x10` | `int32_t` | 0..1000 in 0.1% units (1000 = 100.0%; integer tenths of a percent); `-1` when unknown while active |
| `offset` | `int64_t` | 0-based Unicode scalar offset in the reader-extracted current chapter text (same convention as `book.json` §6 `chapters[].offset`, default 0); `-1` when unknown while active |
| `reserved` | `int32_t` | always 0 |
| `book_id` | `char[65]` (max 64 token bytes + NUL) | stable sidecar token; empty unless `MOS_READING_CTX_HAS_BOOK_ID` |
| `title` | `char[129]` (max 128 bytes + NUL) | book title; empty when unknown |
| `author` | `char[97]` (max 96 bytes + NUL) | author; empty when unknown |
| `chapter_title` | `char[129]` (max 128 bytes + NUL) | current chapter title; empty when unknown |
| `quote` | `char[257]` (max 256 bytes + NUL) | selected passage; empty unless `MOS_READING_CTX_HAS_QUOTE` |

Flags:

| flag | value | set when |
|---|---|---|
| `MOS_READING_CTX_ACTIVE` | `1u << 0` | a book is open and published |
| `MOS_READING_CTX_HAS_BOOK_ID` | `1u << 1` | `book_id` is a valid stable token from the sidecar |
| `MOS_READING_CTX_HAS_CHAPTER` | `1u << 2` | `chapter_index` is known (`>= 0`) |
| `MOS_READING_CTX_HAS_PAGE` | `1u << 3` | `page` is known (`>= 1`) |
| `MOS_READING_CTX_HAS_PERCENT` | `1u << 4` | `percent_x10` is known (`0..1000`) |
| `MOS_READING_CTX_HAS_QUOTE` | `1u << 5` | `quote` contains a supplied selection |
| `MOS_READING_CTX_HAS_OFFSET` | `1u << 6` | `offset` is known (`>= 0`) |
| `MOS_READING_CTX_TRUNCATED` | `1u << 7` | at least one string exceeded its array cap and was truncated |

Rules:

- Unknown values are flagged, never fabricated: while `ACTIVE` is set, an
  unknown numeric field is `-1` and its `HAS_*` flag is clear (except
  `TRUNCATED`, which is a status). An invalid `book_id` is treated as unknown
  (empty, no `HAS_BOOK_ID`), not exposed.
- String caps are byte capacities including the NUL. Input longer than the cap
  is truncated without splitting a UTF-8 code point and `TRUNCATED` is set;
  output is always NUL-terminated. The flag reflects the current snapshot (a
  later shorter update clears it unless another field is still truncated).
- No book open / after clear: the snapshot returns `MOS_OK` with `flags == 0`,
  every string empty, every numeric field `0`, `revision` still monotonic. This
  is the explicit no-active context; a stale `quote` can never survive close,
  failure or book change.
- Mutable source strings published by the reader/shell are copied immediately;
  mutating them later does not change the store. Mutating a returned snapshot
  does not change the runtime store.

## 3. Version, size and return values

Caller setup:

```c
mos_reading_context_t ctx;
memset(&ctx, 0, sizeof(ctx));
ctx.struct_size = (uint32_t)sizeof(ctx);
ctx.version = MOS_READING_CONTEXT_VERSION;
mos_result_t rc = api->reading_context_get(api->host_context, &ctx, (uint32_t)sizeof(ctx));
```

The call requires `out != NULL`, `out_size >= sizeof(mos_reading_context_t)`,
`out->struct_size == sizeof(mos_reading_context_t) == out_size`, and
`out->version == MOS_READING_CONTEXT_VERSION` (version 1). Validation happens
before any write.

| return | meaning |
|---|---|
| `MOS_OK` | snapshot copied; inspect `MOS_READING_CTX_ACTIVE` (clear = explicitly no book open) |
| `MOS_ERR_DENIED` | app lacks `user-read`/`user-write` or `MOS_CAP_READING_CONTEXT`; output untouched |
| `MOS_ERR_INVALID` | NULL `out`, short `out_size`, wrong/mismatched `struct_size`; output untouched |
| `MOS_ERR_UNSUPPORTED` | `out->version` is not `1`; output untouched |

Future snapshots may raise the version/size; v1 hosts reject them without
overflowing or partially writing. Old apps against a newer host keep passing
their v1 size/version. Apps must still guard the field itself for old hosts
that do not have it.

## 4. Polling, revision and lifetime

- No async callbacks, subscriptions or handles. Poll `reading_context_get`
  when the consuming screen/app needs context (or periodically while visible);
  a changed `revision` means the snapshot may differ. `revision` changes on
  open, page/chapter/progress changes, quote changes, close and clear; a plain
  query never increments it. Identical republishes do not churn it.
- Store lifetime is the runtime lifetime. The runtime copies into the caller's
  struct on every call; the returned struct is owned by the caller and remains
  valid until the caller overwrites/reuses it. The runtime store is guarded by
  a mutex for publisher/app-task access.
- The native reader publishes on a successful open, successful page turn,
  chapter change, repagination/viewport change, progress save/publish-card
  update. It clears on close, open failure/unsupported format/render failure
  and before opening a different book. Shell failure paths also clear. Reading
  card settings (`reader.title/chapter/percent/path`) and on-demand pagination
  behavior are unchanged.

## 5. Native publisher and quote hooks

Publisher hooks (native firmware only; in
`os/interfaces/mos_reading_context.h`, no LVGL/vendor types):

```c
typedef struct {
    const char* book_id;       /* NULL/"" unknown; valid token only */
    const char* title;         /* NULL/"" unknown */
    const char* author;        /* NULL/"" unknown */
    const char* chapter_title; /* NULL/"" unknown */
    int32_t chapter_index;     /* 0-based text/reading chapter; <0 unknown */
    int32_t page;              /* 1-based current-chapter page; <1 unknown */
    int64_t offset;            /* 0-based Unicode scalar offset; <0 unknown */
    int32_t percent_x10;       /* 0..1000; outside range = unknown */
} mos_reading_context_update_t;

void mos_reading_context_publish(const mos_reading_context_update_t* update);
void mos_reading_context_set_quote(const char* quote);
void mos_reading_context_clear(void);
```

- `publish()` activates the snapshot and copies strings. `NULL` update is
  ignored. Changing the active book/book_id/title/author/chapter/indices/page/
  offset/percent clears any prior quote (a quote selected on the old page must
  not leak into the new page/chapter/book). Republishing the same position
  preserves the selection.
- `set_quote(NULL)` / `set_quote("")` clears the quote; non-empty text sets it
  (bounded/truncated). It only works while a context is active and never
  activates a closed context. Text selection UI is P2-04: P1-02 exposes the
  hook; the default is no selected quote (`quote` empty, `HAS_QUOTE` clear).
- `clear()` zeroes the active snapshot, all strings including `quote`, and
  numeric fields; repeat clears do not increment revision.
- All three are safe to call from the UI/publisher task; strings copied under
  the store lock.

## 6. Stable book identity (`<book>.book.json`)

Contract source: `docs/USER-AREA-CONTRACT.md` §6. The canonical sidecar is
`user/books/<filename>.book.json` (for a book path `B`, the sibling path
`B.book.json`). Fields used here:

- `version` integer `1` (missing means 1 per §3). Any other value/type is
  unsupported/malformed -> identity unavailable, file untouched.
- required `book_id` string matching `^[a-z0-9][a-z0-9._-]{0,63}$`.
- optional `title`, `author` strings (used for the snapshot when non-empty and
  present). Unknown fields are ignored; malformed JSON/type/invalid token ->
  unavailable.

Lifetime/failure rules:

- The owning reader resolves identity on open via
  `mos_reading_identity_ensure(book_path, &identity)`.
- If a sibling sidecar exists (valid or malformed), it is only read and never
  rewritten/removed. Malformed/unsupported/invalid sidecars leave `book_id`
  unavailable and reading proceeds normally.
- If no sibling sidecar exists and the book is a `.epub`/`.txt` under the
  canonical `<user_root>/books/` area, the runtime generates an opaque token from file
  content chunks + size (never from mutable title/path), collision-checks it
  against valid sidecars under `user/books/` and `user/audiobooks/` (suffix
  `-2`.. if needed), writes a complete sibling temp
  `.<filename>.book.json.tmp` (checked write/flush/close/readback), re-checks
  the destination is absent, and renames it into place. Existing sidecars and
  the book are never overwritten or deleted; any write/rename/open failure
  removes the owned temp if possible and leaves identity unavailable.
- Books outside `user/books/` (or `.ebook` files) with no sidecar never get a
  new sidecar (imported/legacy books remain readable; identity stays unavailable
  with `HAS_BOOK_ID` clear). An existing sibling sidecar is still honored so
  moved books keep identity. Never derive an ID from a title or path inside any
  consumer.
- `docs/USER-AREA-CONTRACT.md` §6 requires sidecar presence/validity for
  machine links; without a valid ID consumers must omit machine book links and
  show human title/author only.

## 7. Chapter-index distinction and EPUB spine caveat

`chapter_index` is the native mReader's 0-based **reading chapter** index
(`BookSession::ChapterIndex()`), and `chapter_title` is its current TOC title.

- For `.txt`, this is the reader's extracted text chapter index used for
  chapter-level matching with a paired `.txt` `book.json` `chapter` mapping.
  Extraction follows the native reader engine (not changed by P1-02); a future
  read-along task must validate its own extraction compatibility as well.
- For EPUB, `USER-AREA-CONTRACT.md` §6 defines `spine` as the 0-based OPF
  `itemref` index in document order across all itemrefs. The native reader's
  reading-chapter index is not proven to equal that OPF itemref index in P1-02;
  the vendor headers expose no such proof here. **P1-02 therefore makes no
  read-along mapping or spine-equality claim for EPUB.** Consumers/Audiobooks
  must not treat `chapter_index` as OPF `spine` until a later task proves or
  translates the mapping.
- `offset` is also reported unknown (`-1`, no `HAS_OFFSET`) by the native
  publisher: the native session currently exposes content-block byte anchors
  rather than the 0-based Unicode scalar offset in reader-extracted chapter
  text required by `book.json`. The store/ABI support a known offset when a
  future publisher computes it; it is never fabricated from page numbers.

## 8. Consumer example and old-host fallback

```c
#include <string.h>
#include "mos_api.h"

static void show_context(const struct mos_api* api) {
    /* 1. old host: field absent from the table, or pointer NULL */
    if (api->abi_version < 2 || !MOS_HAS_FIELD(api, reading_context_get) ||
        api->reading_context_get == NULL) {
        /* fallback: no public context on this host */
        return;
    }
    /* 2. permission/cap fallback: an app without user-read sees cap clear */
    if ((api->caps & MOS_CAP_READING_CONTEXT) == 0) {
        /* fallback or explain missing user-read/user-write permission */
        return;
    }

    mos_reading_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.version = MOS_READING_CONTEXT_VERSION;
    mos_result_t rc = api->reading_context_get(api->host_context, &ctx,
                                               (uint32_t)sizeof(ctx));
    if (rc == MOS_ERR_DENIED) {
        /* permission/cap denied; keep app working without context */
        return;
    }
    if (rc != MOS_OK || (ctx.flags & MOS_READING_CTX_ACTIVE) == 0) {
        /* rc == MOS_OK + ACTIVE clear is the explicit no-book-open context;
         * other errors (INVALID/UNSUPPORTED) use the same fallback */
        return;
    }

    /* Active: ctx is an owned copy; strings are bounded/NUL-terminated. */
    const char* title = ctx.title; /* may be empty */
    int chapter = (ctx.flags & MOS_READING_CTX_HAS_CHAPTER) ? ctx.chapter_index : -1;
    int page = (ctx.flags & MOS_READING_CTX_HAS_PAGE) ? ctx.page : -1;
    int pct_x10 = (ctx.flags & MOS_READING_CTX_HAS_PERCENT) ? ctx.percent_x10 : -1;
    const char* quote = (ctx.flags & MOS_READING_CTX_HAS_QUOTE) ? ctx.quote : "";
    (void)title; (void)chapter; (void)page; (void)pct_x10; (void)quote;
}
```

Polling example: remember the last successful `ctx.revision` and re-query on
screen refresh/timer; when `revision` changes, re-render, and when `ACTIVE`
clears show the no-book state (the snapshot has already cleared `quote`).

## 9. Simulator, host mocks and tests

- `sim/sim_api.c` exposes `reading_context_get` with the same buffer/version/
  size validation and a deterministic closed/no-active snapshot (the simulator
  has no native mReader); `sim/scripts/reading_context.script` is a base input
  script for a consumer app's closed-state fallback.
- `sdk/host/mock_host.h` and `sdk/host/mos_host.c` provide deterministic
  inactive snapshots with the same validation; `MockReadingContextSet()` in
  `mock_host.h` can seed a test snapshot and advances the mock revision.
- `os/components/runtime/host_test/test_reading_context.c` (compiled by
  `host_test/run.sh` with `mos_reading_context.c`, independent of LVGL) covers:
  opened/updated/closed context and revision; owned copy, UTF-8 truncation,
  version/short-buffer/no-write rejection; invalid/unknown values; quote
  stale-clearing on page change and close; permission/cap denial; old
  `struct_size`/`MOS_HAS_FIELD`/NULL-field fallback; sidecar valid/missing
  version/malformed/future/invalid token/no-sidecar assignment/collision/
  failure/legacy preservation.

## Locking and recovery

The runtime initializes the context mutex before publisher/app tasks start;
allocation failure disables the capability, never permits unlocked access.
Quote array tails are zeroed. Identity persistence validates the complete
relative path, creates its temp exclusively, preserves existing recoverable
temps and treats unreadable/depth-limited scans as incomplete. Regression
assertions cover these failure cases. The native reader diagnostic also checks
live context publication and revision changes when advancing a chapter.
