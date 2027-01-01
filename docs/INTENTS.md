# Typed public intents (P1-05)

_2026-12-16. A native Reader or a permission-checked app submits one bounded
typed public intent through the append-only app ABI. The runtime copies the
owned payload, the shell UI pump routes it after the submit callback has
returned, and the correct registered handler (or built-in native Reader) takes
or finishes it. No private callbacks, cross-app source includes, caller
pointers or automatic call/SMS/network actions are involved._

Implementation: `sdk/include/mos_api.h`, `os/interfaces/mos_intents.h`,
`os/components/runtime/{mos_intents.c,mos_abi.c,mos_manifest.c,mos_registry.c}`,
`os/components/shell/{mos_shell.c,shell_reader.c}`. Docs/ABI metadata:
`os/components/runtime/ABI-ADDITIONS.md`, `sdk/abi_symbols.txt`,
`sdk/README.md`. Simulator/mocks/sample: `sim/sim_api.c`,
`sim/scripts/intents.script`, `sdk/host/{mock_host.h,mos_host.c}`,
`sdk/samples/intents/intents.c`.

## 1. Public ABI

`struct mos_api` appends four fields AFTER `reading_context_get` (all prior
offsets unchanged):

```c
mos_result_t (*intent_submit)(void* host, const mos_intent_t* intent,
                              uint32_t intent_size, uint32_t* request_id_out);
mos_result_t (*intent_status)(void* host, mos_intent_result_t* out,
                              uint32_t out_size);
mos_result_t (*intent_take)(void* host, uint32_t request_id,
                            mos_intent_t* out, uint32_t out_size);
mos_result_t (*intent_finish)(void* host, uint32_t request_id, uint32_t outcome);
```

- Capability bit: `MOS_CAP_INTENTS = 1ull << 15`, appended after
  `MOS_CAP_READING_CONTEXT` (bit 14). An app checks `MOS_HAS_FIELD(api,
  intent_submit)` (and the other fields), non-NULL pointers and the cap before
  calling. Missing field/pointer/cap or a shorter old table is an explicit
  fallback; the caller keeps working without intents.
- Notebook handoff capability: `MOS_CAP_INTENT_NOTE_HANDOFF = 1ull << 20`,
  appended at the END of the capability enum after `MOS_CAP_AUDIO_QUEUE` (19).
  It gates the new `edit-note`/`edit-daily-note` actions and the `CREATE_NEW`/
  `RETURN_TO_ORIGIN` flags; no new `struct mos_api` field was added. An old host
  lacks this bit (and rejects unknown actions/flags), so a consumer must check
  it before submitting the handoff. The bit says the host implements the
  validation and shell return below; it is not an app capability.
- `mos_intent_t` and `mos_intent_result_t` are version 1 fixed owned structs
  (scalar fields and NUL-terminated UTF-8 arrays). Callers zero the struct,
  set `struct_size = sizeof(...)` and `version = MOS_INTENT_VERSION`. There are
  no stored pointers or callbacks. Validation requires exact header size and
  version (wrong version -> `MOS_ERR_UNSUPPORTED`, short/mismatched size ->
  `MOS_ERR_INVALID`). Over-long/unterminated/invalid-UTF-8 strings are rejected;
  word/definition/draft strings are NEVER silently truncated.
- `intent_submit` copies the payload into the one in-flight slot and returns
  `MOS_OK` with a nonzero monotonic `request_id_out`. Errors: `MOS_ERR_BUSY`
  (one request already in flight), `MOS_ERR_DENIED` (app permission scope),
  `MOS_ERR_UNSUPPORTED` (unknown action/wrong version or unavailable host cap),
  `MOS_ERR_INVALID` (NULL/size/fields/UTF-8/date/path/phone/source context).
- `intent_status` copies an owned snapshot of the current/last request:
  `request_id`, `action`, `state` (`IDLE`/`PENDING`/`DONE`), `outcome` and
  fixed `detail` text. Output header/version is validated before writing;
  errors leave caller output untouched. Status is scoped to the source or
  handler participant in that request; unrelated apps get `MOS_ERR_DENIED`.
- `intent_take` is only for the correct registered handler after routing; it
  returns a fresh owned copy of the payload for the matching active request id.
  Wrong app -> `MOS_ERR_DENIED`; stale/mismatched/non-handler state ->
  `MOS_ERR_INVALID`.
- `intent_finish(request_id, outcome)` is only for that handler and requires a
  matching active request id and a terminal outcome (`OK`, `BUSY`, `DENIED`,
  `UNSUPPORTED`, `UNAVAILABLE`, `CANCELLED`, `FAILED`). Stale ids return
  `MOS_ERR_INVALID` and never complete a newer request.

## 2. Required actions, validation and source permissions

| action id | manifest name | required fields (validated) | source permission scope |
|---|---|---|---|
| `MOS_INTENT_OPEN_DAILY_NOTE` (1) | `open-daily-note` | `date` exact local Gregorian `YYYY-MM-DD` (calendar/leap validated) | `user-write` |
| `MOS_INTENT_OPEN_PATH` (2) | `open-path` | `path` public `user/...` resolved via `mos_path_user_resolve` (no `sd/`, private or escape) | `user-read` (write implies read) |
| `MOS_INTENT_OPEN_BOOK` (3) | `open-book` | `path` public `user/...`; `chapter_index` `-1` or `>=0`; optional UTF-8 `quote` | `user-read` |
| `MOS_INTENT_ATTACH_VOICE_NOTE` (4) | `attach-voice-note` | `path` public `user/...`; optional owned P1-02 `source` snapshot | `user-write` |
| `MOS_INTENT_LOOKUP_WORD` (5) | `lookup-word` | non-empty bounded `word` | none |
| `MOS_INTENT_CREATE_FLASHCARD` (6) | `create-flashcard-draft` | non-empty bounded `word`/front, non-empty `definition`/back, optional `deck`; optional owned P1-02 `source` snapshot | `user-read` |
| `MOS_INTENT_OPEN_FILE` (7) | `open-file` | `path` public `user/...` | `user-read` |
| `MOS_INTENT_DIAL` (8) | `dial` | `number` prefilled `+`/digits, 3..20 digits, max 32 bytes | none |
| `MOS_INTENT_OPEN_SMS_THREAD` (9) | `open-sms-thread` | same phone validation | none |
| `MOS_INTENT_EDIT_NOTE` (10) | `edit-note` | `path` `user/notes/...md` (nested, non-empty `.md` leaf); optional `CREATE_NEW`/`RETURN_TO_ORIGIN` (below) | `user-write` |
| `MOS_INTENT_EDIT_DAILY_NOTE` (11) | `edit-daily-note` | `date` exact local Gregorian `YYYY-MM-DD`; optional `RETURN_TO_ORIGIN` | `user-write` |

- Every fixed array must contain a NUL within its bound and valid UTF-8; no
  truncation occurs on submit/take/dispatch/status.
- Dates: exact 10-byte `YYYY-MM-DD`, real Gregorian date including leap-year
  rules (invalid `2026-02-30`, `2024-2-1`, `0000-...` rejected).
- Public paths: must start with `user/` and pass the existing runtime user
  scoping helper (`mos_path_user_resolve`), which rejects `user/`, `..`,
  absolute paths, `sd/...`, backslashes, colons, control chars, empty segments
  and paths escaping `user/`. App-private paths and `sd/` are never accepted.
- Optional source context (`MOS_INTENT_FLAG_HAS_SOURCE`) is a fixed owned copy
  of `mos_reading_context_t`: exact `struct_size`/version, known flags, bounded
  valid UTF-8 arrays, valid `book_id` token when flagged, consistent numeric
  flags/ranges. Mutating the caller's snapshot after submit/take cannot change
  stored/returned copies.
- Dial and SMS intents always target a UI confirmation path (the handler app
  fills the dialer/SMS composer and the user confirms). The host never places a
  call or sends a network/SMS action automatically. No microphone/audio work is
  added by this contract.
- Handler permissions are checked too: `notes` needs `user-write` for
  open-daily-note and both edit actions, and `user-read` for open-path;
  `voicenotes` needs `user-write` for attach-voice-note; `files` needs
  `user-read`; `dictionary`/`flashcards`/`phone`/`messages` require no
  additional user-area permission, but still must be the fixed owner and
  declare the action.
- Handoff flags: `MOS_INTENT_FLAG_CREATE_NEW` (bit 1) is accepted only with
  `edit-note`; `MOS_INTENT_FLAG_RETURN_TO_ORIGIN` (bit 2) only with `edit-note`
  or `edit-daily-note`. Any other combination or unknown flag bit rejects the
  payload as `MOS_ERR_INVALID`. The old `open-path`/`open-daily-note` actions
  keep their read/write rules and accept neither flag. The native submit seam
  rejects `edit-note`/`edit-daily-note` with `MOS_ERR_UNSUPPORTED` (app-to-app
  only); flags on old native actions are invalid as above. The host validates
  the path/date and copies the payload but never creates, truncates or
  pre-fills a note.

## 3. Manifest handler declarations and fixed ownership

`manifest.json` gains an optional validated field:

```json
"intents": ["open-daily-note", "open-path", "edit-note", "edit-daily-note"]
```

- Unknown names, wrong types, empty entries or duplicate declarations reject
  the manifest at parse time (fail closed rather than silently ignore).
- Absence means zero handlers. Older installed apps without declarations are
  therefore never assumed to handle intents.
- The registry stores the declared action bits per app record. Routing checks
  the installed app AND its declaration AND handler permission before
  navigation. Hardcoded app ids are not advertised as handlers by presence
  alone.
- Fixed first-party owner mapping (an unrelated app declaring the action is
  ignored and cannot take/finish the payload):

| action | fixed owner | kind |
|---|---|---|
| open-daily-note, open-path | `notes` | app (declaration + permission required) |
| edit-note, edit-daily-note | `notes` | app (declaration + user-write; the old Notes package does not declare them, so it is never handed a deferred edit) |
| open-book | `reader` | built-in native mReader |
| attach-voice-note | `voicenotes` | app (declaration + permission) |
| lookup-word | `dictionary` | app (declaration) |
| create-flashcard-draft | `flashcards` | app (declaration; draft is never given to another app) |
| open-file | `files` | app (declaration + permission) |
| dial | `phone` | app (declaration) |
| open-sms-thread | `messages` | app (declaration) |

## 4. State machine, routing and fallback

One bounded request is in flight globally:

`IDLE -> QUEUED (submit) -> ROUTING (shell UI-pump dispatch) -> HANDLER
(launch acknowledged) -> DONE (terminal outcome; active cleared)`.

- Submit only queues and copies; routing happens on the shell UI pump
  (`mos_shell_pump` -> `mos_intents_dispatch`) AFTER the submitting callback
  returned. No callback, popup or Reader selection UI is added here.
- `mos_intents_dispatch(..., ui_busy)`: if a call overlay/modal owns input
  (`ui_busy`), the queued request ends `BUSY` without navigation. Otherwise it
  resolves the fixed owner; missing app / old app without declaration ->
  `UNAVAILABLE`; handler permission denial -> `DENIED`; unknown action ->
  `UNSUPPORTED`. The shell shows deterministic fallback text
  (`mos_intents_fallback_text`: e.g. "Flashcards is not installed"), keeps the
  source untouched and clears pending state. A request is never dispatched
  twice.
- The shell acknowledges navigation with `mos_intents_route_ack(id, launched)`.
  `launched == false` (failed handler launch) ends `FAILED` with active cleared
  and no handler payload accessible. Successful launch enters `HANDLER`. A
  failed launch of a return-enabled notebook edit still reopens the source app
  (or Home if it is gone); see section 5.
- Handler `intent_finish` or handler app close without finish ends a terminal
  DONE outcome (`CANCELLED` on close) and clears active; source release while
  QUEUED cancels, while ROUTING survives because the shell is closing the
  previous foreground app as part of navigation. No orphan pending requests.
  A return-enabled edit is intentionally kept in `HANDLER` through the whole
  edit session until Notes finishes; it is not a launch acknowledgment.
- Request ids are nonzero, monotonic and avoid reusing the previous result id;
  every take/finish/status/ack checks the matching id. Pending state is cleared
  on launch failure, cancel, close and relaunch.
- Native submit seam: `mos_intents_submit_native(source_id, ...)` in
  `os/interfaces/mos_intents.h` uses the same validation/state machine without
  an app manifest permission gate (native trusted source id, e.g. `"reader"`).
- Because the host copies owned payloads into fixed arrays, caller mutation
  after submit and returned-copy mutation after take/status cannot alter host
  state or private data. Taking/finishing is allowed only for the correct
  fixed owner/registered handler.

## 5. Notes/Vault notebook handoff (P1-05b)

This is the contract Vault and Notes implement over the shared `user/notes/`
Markdown notebook. Notes owns every write; Vault (and Calendar for the daily
path) only requests an edit. The host validates the request and navigates; it
never creates, truncates or pre-fills a note.

### 5.1 Actions and flags

| action | payload | use |
|---|---|---|
| `edit-note` | `path` = `user/notes/...md` | open an existing nested note in Notes, or request a new note with `CREATE_NEW` |
| `edit-daily-note` | `date` = `YYYY-MM-DD` | open/create the exact `user/notes/YYYY-MM-DD.md` day note |

- `MOS_INTENT_FLAG_CREATE_NEW`: valid only with `edit-note`. The target path
  may be missing at submit/dispatch. The host never creates an empty file. If
  the file is absent, Notes creates it only when the user saves real content;
  Cancel or a failed save leaves no file. If the file already exists, this flag
  never truncates or overwrites it; Notes edits the existing file (or fails
  honestly). The path must end in `.md` and live under `user/notes/`; nested
  folders are valid.
- `MOS_INTENT_FLAG_RETURN_TO_ORIGIN`: valid only with `edit-note` or
  `edit-daily-note`. It makes the request stay pending through the edit session
  and asks the shell to reopen the originating app when Notes finishes. Without
  it the edit action may finish immediately after opening, matching the old
  `open-path`/`open-daily-note` behavior. The two flags may be combined.
- Both actions are fixed-owner `notes`; source and handler both require
  `user-write`. Unknown flag bits and flags on old actions are rejected as
  `MOS_ERR_INVALID`. The native submit seam rejects `edit-note`/
  `edit-daily-note` with `MOS_ERR_UNSUPPORTED`; the new flags are valid only
  with those actions, so they cannot be used on the native seam.
- New actions exist instead of putting flags on `open-path`/`open-daily-note`
  because currently installed Notes packages declare those old actions and
  finish immediately after opening. Flags alone cannot distinguish them from a
  Notes that honors the deferred contract, so an old handler would be handed a
  return-enabled edit and bounce the user back before editing. With the new
  actions, an old Notes package routes to `UNAVAILABLE` (honest "Notes is not
  installed" fallback) while existing `open-path`/`open-daily-note` callers
  keep their immediate-open semantics.

### 5.2 Notes handler contract (exact finish timing)

The Notes package must declare `edit-note` and `edit-daily-note` in its
manifest and require `user-write`. On dispatch it takes the owned payload.

For a request with `RETURN_TO_ORIGIN`:

1. The request remains `PENDING` in the runtime (and the single in-flight slot
   is `BUSY`) for the whole edit session. The intent is **not** finished at
   open, at launch acknowledgment, or while the user can still edit.
2. Notes finishes the intent exactly once when the edit session ends:
   - Save completes durably, or Back/close leaves the saved content persisted:
     `MOS_INTENT_OUTCOME_OK`.
   - Cancel, discard, or app close without a successful save:
     `MOS_INTENT_OUTCOME_CANCELLED`.
   - The note cannot be opened/read, the save fails, or another truthful
     open/save failure: `MOS_INTENT_OUTCOME_FAILED`. The previous file stays
     intact; a failed `CREATE_NEW` save leaves no new file.
3. If Notes closes without calling `intent_finish`, the runtime records
   `CANCELLED` (never `OK`). Notes must not call `finish` twice; a second call
   with the same id returns `MOS_ERR_INVALID`. A save is reported as `OK` only
   after the file is safely persisted, not merely when the Save button is
   tapped.
4. Notes must still work with existing non-return requests: current
   `open-path`/`open-daily-note` behavior (finish after opening) and
   `CREATE_FLASHCARD`/other actions are unchanged. Only return-enabled edit
   requests defer the finish.

### 5.3 Shell return and fallback

- The originating app identity is the runtime's existing dispatch `source_id`
  (e.g. `vault`). The shell stores it with the routed request; no app-specific
  hardcoding is involved.
- When a return-enabled request reaches a terminal outcome (Notes Save/Cancel/
  failure/close, or a handler close that the runtime cancels), the shell closes
  the handler and launches the originating app fresh. Vault therefore starts a
  new process and must rebuild its derived index/results from `user/notes` on
  launch; no callback, result delivery or file watcher is added. Vault refresh
  is via this normal relaunch (and its existing manual/refresh paths).
- If the source app is no longer installed, or its launch fails, the shell
  closes the handler and falls back to Home with an honest message. It never
  leaves Notes in front pretending the return succeeded.
- If the Notes handler launch itself fails after a return-enabled request was
  dispatched, the shell returns to the originating app (or Home if gone/
  failing) just as for a terminal edit. `MOS_INTENT_OUTCOME_FAILED` is recorded.
- Explicit Home or any other user navigation during the edit abandons the
  return and leaves that navigation in effect. Handler close/Back without
  explicit Home is still the return path. The native Reader return flow is
  unchanged and only applies to its existing open-book/Flashcards behavior;
  the handoff is app-to-app only.
- Missing/old Notes (no declarations), permission denial, a busy call overlay
  and other pre-navigation dispatch failures report their deterministic
  fallback while the source stays in front; no return is needed because no
  navigation happened.

### 5.4 Consumer checklist

- **Vault (and Calendar):** feature-check `MOS_CAP_INTENT_NOTE_HANDOFF` and the
  intent fields/cap; submit `edit-note` with the exact nested path or
  `edit-daily-note` with the validated local date; add `CREATE_NEW` for New and
  `RETURN_TO_ORIGIN` for Edit/New/Today. Require `user-write`. Do not create or
  prefill the target yourself. Expect a fresh launch on return and rescan
  `user/notes` to refresh the index/results; show the `UNAVAILABLE`/`DENIED`
  fallback if Notes is old/missing/lacks write. Existing imported/legacy Vault
  folders remain separate; import is explicit and non-destructive.
- **Notes:** add both action names to the manifest and `user-write`; take the
  payload, validate that the path is inside `user/notes/`, open the exact file
  without copying it, preserve frontmatter/tags/wiki links/attachments (refuse
  lossy edits read-only), and own safe atomic saves. Never create from Vault or
  the host; create only on a real save for `CREATE_NEW`/daily. Finish exactly
  once with the truthful timing above. On save failure keep the previous file.
- **Old host/runtime:** lacks `MOS_CAP_INTENT_NOTE_HANDOFF`; rejects the new
  action ids/flags. New apps must check the cap and use their own old-host
  fallback (e.g. existing `open-path`/`open-daily-note` or an explanatory
  message). Simulator, host mocks and the sample advertise/validate the same
  capability and actions (parity); an app on an old host still degrades
  explicitly.

## 6. Native Reader return state

- The shell records an explicit return snapshot before leaving Reader for a
  Flashcards draft: `shell_reader.c` saves reading progress and stores the
  absolute book path plus captured chapter/page in fixed scalar/array state
  (no LVGL pointers). `mos_shell_reader_close()`/app-root cleanup can then free
  the page/library widgets and close the reader engine safely.
- On Save/Cancel from the Flashcards handler (terminal finish or handler
  close) or failed launch, `mos_shell.c` closes the handler app if needed and
  reopens Reader through the explicit snapshot rather than relying on a mutable
  last-book setting. Restoration uses the public reader API: reopen saved path
  (stock progress source anchor) and verify/adjust to the captured
  chapter/page with bounded page turns using `mos_reader_next_page/prev_page`
  and the published reading context.
- Native open-book routing resolves the validated `user/...` path to an
  absolute card path and opens the book in Reader. **Known gap:** the current
  `mos_reader.h` exposes no seek/set-chapter/quote-anchor API, so exact
  chapter/quote positioning cannot be applied yet. The smallest missing native
  interface is a reader-engine call such as
  `mos_reader_open_at(path, font, chapter_index, quote_or_offset)` (or a
  public seek-to-chapter/offset/id function) implemented in
  `os/components/reader/`; it is reported rather than claimed. The open-book
  action validation, native target routing, path opening and fallback are
  wired.

## 7. Simulator, mocks, sample and tests

- `sim/sim_api.c` implements the four intent fields with the same header,
  validation, owned-copy, one-in-flight BUSY, PENDING status and take/finish
  source-denial semantics; no package registry/handler UI is simulated. It
  advertises `MOS_CAP_INTENTS` and `MOS_CAP_INTENT_NOTE_HANDOFF` and validates
  the notebook handoff actions/flags/paths/dates with the same rules as the
  runtime.
- `sim/scripts/intents.script` plus `sdk/samples/intents/intents.c` is an
  executable consumer for `sim/run.sh intents`: validations, owned submit,
  BUSY, status/request-id, source take/finish denial, old shorter table
  (`MOS_HAS_FIELD` false while old `reading_context_get` offset remains valid),
  missing cap bit and NULL field pointer fallbacks. It renders a pass label
  and returns nonzero on any failed check.
- `sdk/host/mock_host.h` and `sdk/host/mos_host.c` implement matching mock
  intent fields, cap and state helpers; `MockInit` exposes full pointers and
  `MockIntentComplete`/`MockIntentLastPayload` let app tests complete/inspect
  pending requests deterministically.
- `os/components/runtime/host_test/test_intents.c` is compiled by
  `host_test/run.sh` with `mos_intents.c` and covers manifest declarations,
  all action validation (dates/paths/UTF-8/caps/phone/source), permission
  matrix, fixed-owner vs unrelated app, missing app/old app/handler denial,
  busy/call overlay, owned payload lifetime, stale request ids, close/relaunch,
  launch failure and the native submit seam. P1-05b adds the notebook
  capability/action/flag gating, nested `user/notes/...md` path and invalid
  path rejection, old-action flag rejection, old Notes handler `UNAVAILABLE`,
  edit source/handler `user-write` denial, deferred finish through a stub Notes
  take (OK/CANCELLED/FAILED, duplicate finish, close-without-finish) and native
  seam rejection.
- `os/components/shell/preview/harness` adds the `intents-selftest` target
  (real `mos_shell.c` + `mos_intents.c`, tiny host stubs and a stub Notes/
  Vault/Flashcards registry). It exercises the real shell pump: return to the
  dispatch `source_id` on OK/CANCELLED/FAILED, handler close (runtime exit),
  handler launch failure, missing-source Home fallback, no return for non-return
  or old-handler requests, and unchanged native Reader open-book/Flashcards
  suspend-restore behavior. Build/run:
  `cmake --build <preview-build> --target intents-selftest` then
  `<preview-build>/intents-selftest` (exit 0 ok, 10 failure).
- `shell_reader.c` reader autotest (`MOS_READER_AUTOTEST`) adds cancellation
  and failed-launch return checks: submit native flashcard draft, suspend
  Reader, close, finish cancellation or fail dispatch/route, reopen and verify
  the same chapter/page/raster hash.

A declared target can take/finish its request during app
startup while routing is in progress, before the shell launch acknowledgement.
The same identity/manifest/permission checks apply. A late acknowledgement
cannot overwrite synchronous completion. The initial P1-05 chapter/quote gap is closed by P2-04a bounded exact native
seek; invalid, ambiguous or missing locations fail explicitly. Opening saved
progress alone is not accepted as a requested chapter/quote match.

The full Reader to Flashcards journey is tested by `tools/emu/reader_flashcards/README.md`. It never runs in
release builds.
