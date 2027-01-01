# Shared user-area contract (v1)

_2026-12-16, P1-01. Accepted for implementation after affected-consumer review. Normative v1
contract for shared user content and local telephony stores. Extends `docs/ROADMAP.md` §4.1/§9; no locked decision is
changed. "Baseline observed" refers to commit `20683a1`; "normative"
items are requirements for the owning apps/services, not yet implemented._

## 1. Baseline observed vs normative

- Baseline: runtime roots are `<sd>/metalio/e-ink/{apps,shared,user}`; `user`/`user/...`
  resolves under the user root; dedicated `shared_read*` APIs address the library; `sd`/`sd/...` is
  whole-card read-only with `sd-read`; other paths are app-relative under
  `apps/<id>/data/`; `mos_runtime_init()` creates `user/`
  (`os/components/runtime/USER-AREA.md`, `mos_paths.c`, `mos_abi.c`).
- Baseline permissions: `user-read` (`1<<8`), `user-write` (`1<<9`, implies read),
  `sd-read` (`1<<10`); P1-04 adds `microphone` (`1<<11`), separate from `audio`.
  Current app availability is tracked in `docs/KNOWN-ISSUES.md` and the `mos-apps` README.
- Baseline Music only: `apps/mp3player` v0.1.0 declares `audio`, `user-read`; its
  roots are `MP3_USER_ROOT "user/music"`, `MP3_APP_ROOT "music"`.
- Normative below: all `user/` subfolders and formats, vCard/telephony stores,
  `device/telephony/`, `microphone`, and folder ownership. Runtime creates only
  `user/`; the first writer creates its subfolder. App settings, resume stamps and
  reading positions stay app-private; the public reading-context contract (P1-02)
  exposes positions without exposing private stores.

## 2. Canonical paths and permissions

All shared content is plain, PC-readable files under `/metalio/e-ink/user/`:

| Path under `user/` | Contents / writer |
|---|---|
| `books/` | `.epub`/`.txt` (mReader); optional `<filename>.book.json` identity sidecar (§6) |
| `audiobooks/<Book>/` | `*.mp3` + optional `book.json` |
| `music/` | flat `*.mp3` and/or one album level `<Album>/*.mp3` |
| `notes/` | `*.md`; day notes exactly `YYYY-MM-DD.md` |
| `voicenotes/` | `YYYYMMDD-HHMMSS.wav` + optional same-stem `.json` |
| `contacts/contacts.vcf` | single vCard 3.0 address book |
| `exports/` | explicit telephony exports (§9) |

- `user/books/` is additive. Preserve existing `/sdcard/metalio/e-ink/books/`,
  books elsewhere on SD, stock `settings/books/` progress and `temp/books/`
  data, and the reader's `@sd/`/`@app/` compatibility keys. No automatic move,
  rename, deletion or migration into `user/books/`. Existing `.ebook` books
  remain readable; their read-along metadata is outside v1. Optional sidecars
  never gate opening an existing book; only the owning reader persists identity.
- `shared/` (`metalio/e-ink/shared/`) is the read-only library: dedicated
  `shared_read`/`shared_read_at` take paths relative to that root; audio accepts
  `audio_play("shared/...")`. Ordinary `file_*`/`dir_list` do not reserve `shared/`
  at baseline: it would address app data. Files library browsing is future work;
  it must use read-only host support or `sd/metalio/e-ink/shared` with `sd-read`.
- `user/` is shared read/write: read/list/play needs `user-read`; create, write,
  append, truncate, rename, remove, mkdir need `user-write`. `sd/...` is read-only
  with `sd-read`; mutating calls are denied. Voice recording also needs the
  `microphone` permission (P1-04), separate from `audio`.
- App path resolution (baseline): exact `user/` prefix (or bare `user` for directory
  calls only) selects user; `users/...` is app-relative; bare `sd` (directories)
  and `sd/...` are card-relative; bare `sd/` is invalid; other ordinary file paths
  are app data. The shared library uses the dedicated APIs above. Reject
  `.`/`..`, absolute paths, `\`, `:`, `* ? " < > |`, control bytes, empty segments
  (`user//x`, trailing `user/`), and relative paths over 200 bytes; re-check root
  containment. `file_rename` write-checks both ends (leaving/entering `user/` needs
  `user-write`); moving out of `user/` requires confirmation where a UI acts.
- Least-write policy (normative; baseline enforces only area-wide permission):
  Notes/Calendar write `notes/`; Voice Notes writes `voicenotes/`; Contacts writes
  `contacts.vcf`; Music/Audiobooks only read audio; Phone/Messages only read
  contacts; Files mutates `user/` only after confirmation. Apps never access another
  app's `apps/<id>/data/` or settings; shared files are the only contract.
- App-generated names use ASCII `[A-Za-z0-9._-]`; readers accept valid UTF-8
  names/spaces. Hidden `.*` entries and temp files are skipped by libraries.

## 3. Common file, write and failure rules

- Encoding: UTF-8 (readers accept optional BOM; writers omit it). Markdown/JSON use
  LF; vCard uses CRLF. JSON documents carry `"version": 1` (integer); absence in a
  v1 file means 1. Telephony records use `v` instead (§9). Unknown fields are
  ignored on read and preserved on rewrite; if preservation is unavailable,
  refuse the rewrite. Invalid version types/values are malformed; unsupported
  positive versions: leave the file untouched, do not
  interpret its new fields, and fall back to base media (MP3/WAV remains usable).
- Saving: never truncate a live file. Write a complete sibling temp
  (`.<name>.tmp`; WAV uses `.<name>.part`), checking all writes for errors/short
  writes. Close and validate the completed temp before `file_rename` to the final
  name, checking its result. Baseline `file_close` returns void, so apps cannot
  claim to detect close/flush failures through that call. Serialize writers per
  target; never remove the previous destination to make a rename succeed. On
  rename failure, keep it and report failure. Only clean recognized owned temps
  after checking for recoverable work; never overwrite another active save.
  The current ABI/SD FAT path
  has no fsync or atomic directory-durability guarantee, so this contract makes
  **no power-loss guarantee**: after sudden loss a file may be old, new, missing,
  or beside a temp. Readers tolerate damage; never auto-delete or auto-rewrite it.
  App install/update/uninstall never removes or migrates `user/` files.
- Failure handling: malformed/truncated file — skip bad file/record or card, show
  a warning, keep other files and base media, never crash; a writer must not
  overwrite a non-empty file it cannot parse. Missing card/area — show storage
  unavailable, do not create on another root, no retry loop, re-scan on return.
  Denied permission — return `MOS_ERR_DENIED`, explain, keep read-only features
  working. Full/IO error — keep the previous complete file, remove temp if
  possible, report error, never loop. Missing link target — warn, keep text.
- Time: day strings and timestamps use the device's local wall-clock date/time.
  On filename collision (same second or clock moved back), append `-2` … `-99`
  before the extension; never overwrite; if exhausted, fail with an error.
  Timezone/DST changes never rename existing files or rewrite stored dates.
  If clock validity is unknown, do not fabricate today or a recording timestamp.
  Existing files and explicitly selected dates remain browsable; request a valid
  date/time before automatic timestamped creation. Calendar must use a public
  local-date/timezone source (shared prerequisite for P1-05/P2-06), not its
  historical UTC/default-date fallback, for capture actions.

## 4. Notes, day notes, quotes and attachments

- All `*.md` in `user/notes/` are notes. Quick-note names are generated as
  `note-YYYYMMDD-HHMMSS.md` (+ collision suffix); any other `.md` is readable.
  Initial-release update (2026-12-17): Notes and Vault share this notebook,
  including Markdown subfolders. Notes edits content; Vault provides folder/tag/
  wiki-link/backlink/search organization over the same files. Daily notes below
  remain at the exact root path. This supersedes the earlier no-folders/tags
  Notes-only limitation; it does not introduce a separate store or rich editor.
  Vault uses user-read and public intents to edit/create via Notes; its own
  derived index/state remain private and rebuildable. Refresh after returning
  from Notes and after external changes; resolve ambiguous links explicitly.
  Notes must preserve existing tags, wiki links, relative attachments and
  imported metadata, or refuse unsafe edits read-only. Existing first-line-title
  files remain supported; imported frontmatter must not be silently rewritten
  into a title. See INITIAL-RELEASE for the complete acceptance journey.
- Day notes are exactly `user/notes/YYYY-MM-DD.md` (local Gregorian date).
  Calendar opens/creates that exact path and Notes edits the same file; no
  suffixed day variants. A renamed/moved day note becomes a quick note; Calendar
  creates a fresh file on request and never deletes the old one.
- Line 1 (after optional BOM and display-stripped `# `) is the title; remaining
  lines are the body. Title line and body are searchable; no front matter.
- Quotes are Markdown blockquotes; attribution is human-readable and the following
  HTML comment is optional machine-readable metadata: `book_id` stable token (§6),
  `chapter` integer ≥0 (0-based text chapter), optional `page` integer ≥1 (1-based
  reader page). Omit unknown tokens; editing preserves the comment verbatim.

```md
> Selected passage …
>
> — *Dune* — ch. 3 — p. 12

<!-- mos-quote book_id=dune-01 chapter=3 page=12 -->
```

- Attachment links are relative Markdown links resolved from the containing
  note's folder, e.g. `[voice note](../voicenotes/20261216-093012.wav)`. Paths use
  `/`; optional `<...>` wrapper or one-pass `%XX` decoding for spaces/non-ASCII.
  Reject `scheme:` targets, absolute paths, `:`, `\`, NUL/control bytes; normalize
  `.`/`..` lexically; the final path must remain inside `user/`. Links escaping
  `user/` or pointing into app data are invalid, never followed. Missing/invalid
  targets warn as missing; link text stays intact; no later decoding is allowed after validation. On Files rename/move of a note
  or target, recompute affected relative links atomically when unambiguous; if
  that cannot be done, complete the move and warn that links may be broken.
  Consumers re-validate links when displaying/opening.

## 5. Voice notes

- Files: `user/voicenotes/YYYYMMDD-HHMMSS.wav` (+ collision suffix `-2` through `-99`) with
  optional same-stem `.json`; timestamps are local wall clock.
- WAV writers emit canonical RIFF/WAVE PCM (format tag 1): mono, 16,000 Hz, signed
  16-bit LE, block align 2, byte rate 32,000. Max 30 min = 1,800,000 ms (57,600,000
  PCM bytes + header), finalized at the limit or on stop/HOME/call/sleep. Recording
  needs the `microphone` permission (P1-04); no background recording. Readers trust WAV
  header/size for duration and reject unsupported formats gracefully; interrupted
  `.part` files are ignored and never listed.
- Sidecar fields (all optional except version if present; unknown fields kept):

| Field | Type | Rules |
|---|---|---|
| `version` | integer | `1`; unknown version -> ignore sidecar, preserve file |
| `title` | string | caption; default WAV stem |
| `duration_ms` | integer ≥0 | advisory; WAV data overrides mismatch |
| `date` | string | `YYYY-MM-DD` local; default filename date; Calendar indexes by this |
| `note` | string | relative path from `user/` to owning note, e.g. `notes/2026-12-16.md`; normalized/contained in `user/` |
| `book_id` | string | stable token (§6); resolve through book identity/public reading context, not an audiobook requirement |
| `chapter` | integer ≥0 | 0-based text chapter index, as in quote metadata and P1-02; not an audio-array index |
| `quote` | string | quoted text annotation |

  Effective date = valid `date`, else filename date; effective title = `title`,
  else stem. Sidecar absence/malformation never hides the WAV; Calendar lists
  recordings by effective date, Notes/mReader link them by relative path.
  A sidecar and WAV are separate saves, not a multi-file transaction: publish
  the finalized WAV first; sidecar failure leaves a usable recording.

```json
{"version":1,"title":"Thought on chapter 3","duration_ms":42000,
 "date":"2026-12-16","note":"notes/2026-12-16.md","book_id":"dune-01",
 "chapter":3,"quote":"Selected passage."}
```

## 6. Audiobooks and `book.json`

- A book identity does not require audio. Optional `user/books/<filename>.book.json`
  (e.g. `Dune.epub.book.json`) carries `version` (integer 1), required `book_id`
  (string), optional `title`/`author` (strings). `book_id` matches
  `^[a-z0-9][a-z0-9._-]{0,63}$`; writers assign a collision-checked opaque token
  once, preserve it on rename/move, and move the sidecar with its book. No title-
  or path-derived identity. Example: `{"version":1,"book_id":"dune-01","title":"Dune"}`.
- P1-02 must expose this same identity for mReader books with or without audio;
  imported books without sidecars remain readable. Until a stable identity is
  assigned/persisted by the owning reader, omit machine links and retain the
  human attribution. Never fabricate an ID inside a consuming app.
- `user/audiobooks/<Book>/` holds ordered chapter `.mp3` files and optional
  `book.json`. Its `book_id` identifies the same work as the paired text sidecar;
  audiobook-only books assign an ID the same way. A text/audio pair sharing one
  ID is intentional. Conflicting text identities, conflicting pair IDs or multiple
  audiobook folders claiming one ID disable automatic association with a warning;
  standalone reading/playback remains usable. Resume stamps remain private.

| Field | Type | Req | Rules |
|---|---|---|---|
| `version` | integer | yes | `1`; missing = 1 |
| `book_id` | string | yes | stable token above |
| `title` | string | no | default folder name |
| `author` | string | no | plain text |
| `epub` | string | no | path relative to `user/` root to `.epub` or `.txt`; normalized, contained in `user/`; missing/invalid disables read-along, audio still plays |
| `chapters` | array | yes | non-empty, ordered audio chapters |
| `chapters[].audio` | string | yes | relative to book folder; `.mp3` (case-insensitive), normalized, contained in book folder; missing file skipped with warning |
| `chapters[].title` | string | no | default audio filename stem |
| `chapters[].spine` | integer ≥0 | no | 0-based OPF `itemref` index in paired EPUB (all itemrefs in document order) where this audio chapter starts |
| `chapters[].chapter` | integer ≥0 | no | 0-based chapter index for a paired `.txt`; EPUB requires a usable `spine` for mapping |
| `chapters[].offset` | integer ≥0 | no | 0-based Unicode scalar offset in the reader-extracted chapter text, default 0; unsupported extraction/offset falls back to chapter start |

- Mapping: audio order is array order; mapped text starts must be nondecreasing.
  Invalid/out-of-range/reversed mappings disable read-along, not playback. For
  EPUB use `spine`; for text use the reader's published `chapter` index. P1-02
  must define the same text index/extraction convention; until then unsupported
  mappings fall back to audio-only. From text position select the greatest mapped
  start not exceeding it (ties: lowest audio-array index); before the first start
  there is no match. Unmapped audio chapters stay audio-only. From audio to text,
  use the active chapter's mapped start; seek within audio never estimates text.
  Skip controls are ±30 s; read-along remains chapter-level, never word-level.
  Missing/malformed/unknown-version `book.json` lists folder MP3s in natural filename
  order as audio-only, warns once, and never rewrites the file.
- Example:

```json
{
  "version": 1,
  "book_id": "dune-01",
  "title": "Dune",
  "author": "Frank Herbert",
  "epub": "books/Dune - Frank Herbert.epub",
  "chapters": [
    { "audio": "01-intro.mp3", "title": "Introduction", "spine": 0 },
    { "audio": "02-chapter-1.mp3", "title": "Chapter 1", "spine": 2 },
    { "audio": "03-appendix.mp3", "title": "Appendix" }
  ]
}
```

- Existing Audiobooks baseline: no `apps/audiobooks` or legacy Audiobooks store
  exists in this checkout; no prior fallback is claimed. The only defined fallback
  is the book.json-less MP3-folder behaviour above.

## 7. Music compatibility (observed baseline)

- Canonical `user/music/` accepts flat `*.mp3` and one album level `<Album>/*.mp3`;
  `.mp3` is case-insensitive; hidden files, non-MP3 and empty folders are ignored;
  no ID3/title assumption in v1.
- Observed `apps/mp3player` v0.1.0: primary `user/music`, falling back to app-private
  `music/` when `user/music` is absent, unreadable or empty; one folder level;
  creates app `music/` when both are absent. That private fallback is legacy read
  compatibility only, not shared storage; Music never writes `user/`. New Music/
  Audiobooks read `user/` with `user-read`; any legacy fallback stays app-local.

## 8. Contacts: vCard 3.0

- `user/contacts/contacts.vcf`: UTF-8, CRLF; writers fold before 75 UTF-8 octets without
  splitting a code point, with CRLF + space; readers unfold space/tab continuations
  ([RFC 2425 §5.8.1](https://www.rfc-editor.org/rfc/rfc2425.html#section-5.8.1),
  [RFC 2426 §2.6](https://www.rfc-editor.org/rfc/rfc2426.html#section-2.6)). Use cards between
  `BEGIN:VCARD`/`END:VCARD`, `VERSION:3.0`, required `FN` and
  `N`, repeatable `TEL;TYPE=CELL,...:+number` lines (`PREF` allowed), standard text
  properties allowed; escape `\`, `,`, `;` and newlines; no binary `PHOTO` in v1.
- Contacts owns writes (`user-read`+`user-write`); Phone/Messages read-only
  (`user-read`) and never write it; Files/PC edits appear on next open/refresh.
  Missing/empty = zero contacts, created on first save. Malformed cards are skipped
  with a warning; a writer must not overwrite a non-empty file it cannot parse.
  Any malformed card/line makes the file non-rewritable unless its raw bytes
  are retained; skipping it for display never permits dropping it on save.
  Unknown properties must survive edits (or the edit is refused). Dial/Message
  preserve stored `TEL` text; number validation/dial normalization belongs to
  P2-17/P2-19, never send arbitrary imported text as modem commands.

## 9. Local SMS and call logs (device-local, future service-owned)

- Ownership: the future cellular/telephony service is the sole owner/writer;
  Phone, Messages and Settings use its public ABI only and never access these
  files or each other's stores. They are not under `user/`, `shared/`, or app
  data, excluded from the Files UI, and never uploaded/cloud-synced. This is
  an ownership convention, not a confidentiality boundary: raw SD/PC access and
  baseline `sd-read` can read these files. Direct app access is forbidden by
  policy; permission enforcement requires its own platform task.
- Location: `<sd>/metalio/e-ink/device/telephony/sms.v1.jsonl` and `calls.v1.jsonl`
  — UTF-8 JSON Lines, one object per line, each with `"v":1`; LF; compacted via
  write+rename per §3. Data survives reboot, app uninstall/reinstall, and
  firmware updates; package install/uninstall never deletes it. Unknown version:
  preserve untouched, report unsupported, do not rewrite. Each record also has
  unique string `id` and `ts_ms` (int64 UTC epoch milliseconds, or null when
  clock is unknown; never invent a timestamp). One current record per ID; status
  changes rewrite the snapshot rather than append ambiguous duplicate IDs.
  Readers handle a torn final line; unsupported/corrupt records are retained and
  block destructive rewrite until explicitly resolved. Bound parsing in the
  service task; oversized records report an error, never silently truncate SMS.

| Store | Additional fields |
|---|---|
| SMS | `thread` string (peer number as stored/grouped); `direction` `in`\|`out`; `body` UTF-8 string; `status` `received`\|`pending`\|`sent`\|`failed`; `read` boolean (`sent` means modem accepted, not delivery confirmed) |
| Calls | `number` string; `direction` `in`\|`out`; `outcome` `answered`\|`missed`\|`rejected`\|`failed`\|`no_answer`; `duration_s` integer ≥0 (0 unless answered) |

- Removed/cleared via Messages/Phone/Settings: the service uses the checked
  write+rename procedure (§3)
  without those records (delete thread = its messages; clear call log = empty file).
  Uninstalling Phone/Messages leaves history; removing SD only removes access.
- Export (explicit user action only): plain JSON to
  `user/exports/sms-YYYYMMDD-HHMMSS.json` or `calls-YYYYMMDD-HHMMSS.json` (timestamp/
  collision/write+rename rules §3; needs `user-write`) with
  `{"version":1,"exported_at":"<UTC ISO-8601>","messages":[...]}` or `"calls"`.
  Exported arrays contain the full versioned records above.
  Exports are ordinary user files (Files/PC may move/delete); the service never
  auto-imports or overwrites them; export failure leaves the store untouched.
