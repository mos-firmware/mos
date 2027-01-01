# Runtime notes for ABI 2.1

_2026-12-14. `sdk/include/mos_api.h` now carries the ABI 2.1 append: the runtime
implements the fields it owns; `display_refresh` and `font_*` are filled by the
shell through `mos_runtime_set_ui_group()`._

## Implemented by the runtime

| field | notes |
|---|---|
| `dir_create(host, path)` | app-scoped, creates parents, rejects relative-escape paths |
| `shared_read_at(host, path, offset, buf, bytes, read)` | read-only `metalio/e-ink/shared/`, 32-bit offsets |
| `secret_set/get/remove` | NVS only, app-scoped namespace, no enumeration, needs manifest `"secrets"` |
| `http_request_ex` | adapter over `services/net` (`mos_net_http_request_ex`), needs manifest `"net"` |
| file/`dir_*` with a `user/...` path | shared `metalio/e-ink/user` area, needs manifest `"user-read"` (read) or `"user-write"` (anything mutating); see `USER-AREA.md` |

`display_refresh` and `font_count/name/available` are UI-owned: they are copied
from the shell's table when it calls `mos_runtime_set_ui_group()`.

`MOS_CAP_SECRETS` (bit 13) and `MOS_CAP_NET` are advertised per app from the
manifest; calls without the permission return `MOS_ERR_DENIED` and log
`operation=... stage=permission result=denied`.

Secrets:

- key 1..64 printable bytes, value 0..2048 bytes; `secret_get` fails rather than
  truncating and NUL-terminates.
- namespace `s` + 14 hex chars of SHA-256(app id); NVS key 15 hex chars of
  SHA-256(secret key). `mos_app_remove(id, keep_data=false)` erases the whole
  namespace (`nvs_erase_all`); `keep_data=true` keeps it for a reinstall.
- `services/net` uses the same store for Wi-Fi credentials
  (`mos_secrets.h`), hence `net` has `PRIV_REQUIRES runtime`.

HTTP:

- `mos_http.c` is now only a code/error adapter: transport, TLS with the IDF CA
  bundle, private-host HTTP policy, header sanitising and streaming live in
  `services/net`. Error mapping: `ARG→INVALID`, `NO_MEM→NOMEM`,
  `TIMEOUT→TIMEOUT`, `DENIED→DENIED`, everything else → `IO`. A completed
  exchange returns 0 with `*status_out` set (including 4xx/5xx).
- The legacy `http_request` field returns `MOS_OK` only for 2xx.
- Logs use `mos_redact_url()`; nothing logs raw app URLs or headers.
  `mos_redact_headers()` covers `Authorization`, `Cookie`, `Set-Cookie`,
  `X-Api-Key`, `X-Auth-Token`, `X-Csrf-Token`, `X-Access-Token` and
  `CF-Access-Client-Secret`.

## Interface needs (maintainer)

1. `os/main/CMakeLists.txt`:
   `REQUIRES mos_hal services runtime shell net`
2. `os/main/app_main.c`, after `mos_hal_init()`:
   ```c
   if (mos_net_init() == MOS_NET_OK) {
       mos_net_wifi_connect_stored();
   }
   ```
3. `tools/mospkg/mospkg.py`: add `"secrets"` to `PERMISSIONS` (already present
   in the current tree; the runtime accepts it either way).
4. `os/interfaces/mos_runtime.h`: add the runtime-owned helpers W3 needs:
   ```c
   void mos_runtime_set_ui_group(const struct mos_api* ui);
   bool mos_runtime_exit_requested(void);
   void mos_runtime_suspend(void);
   void mos_runtime_resume(void);
   ```
5. Certificate-fingerprint pinning is **not** in the ABI 2.1 `http_request_ex`
   signature (it takes no pin argument). If it is still required, append a
   `http_request_pinned(... const char* pin_sha256 ...)` variant; the runtime's
   old pin verifier was removed with the duplicate transport.

---

# ABI 2.3 — audio group (W33)

_2026-12-14. The eight `audio_*` fields appended to `sdk/include/mos_api.h` are
implemented in `os/components/runtime/mos_abi.c` as thin wrappers over
`services/audio` (`mos_audio_*`). The runtime now `REQUIRES audio`; the
dependency is one-way (audio does not depend on runtime)._

## Implemented by the runtime

| field | service call | notes |
|---|---|---|
| `audio_play(host, path, flags)` | `mos_audio_play_file`, `mos_audio_set_loop` | paths as below; `MOS_AUDIO_LOOP` applied on every call, so a previous caller's loop cannot leak |
| `audio_pause(host)` | `mos_audio_pause` | `EINVAL` while idle/not playing -> `MOS_ERR_INVALID` |
| `audio_resume(host)` | `mos_audio_resume` | same |
| `audio_stop(host)` | `mos_audio_stop` | |
| `audio_seek_ms(host, ms)` | `mos_audio_seek` | service clamps to duration |
| `audio_volume(host, percent)` | `mos_audio_volume` | 0..100 checked first; out of range -> `MOS_ERR_INVALID` |
| `audio_route(host, route)` | `mos_audio_route` | ABI `0`=local -> chip mode 1, `1`=BT -> chip mode 2; anything else `MOS_ERR_INVALID` |
| `audio_info(host, out)` | `mos_audio_status` | see below |

Playback is asynchronous (the service's contract): `audio_play` returns after
the decoder opened the file, not when playback ends. Poll `audio_info`.

## Permission and capability

Every one of the eight fields requires **both**

1. the manifest permission `"audio"` (`MOS_PERM_AUDIO`), and
2. `MOS_CAP_AUDIO` in the table's `caps`.

Otherwise the call returns `MOS_ERR_DENIED` and logs exactly

```
operation=audio stage=permission result=denied
```

`MOS_CAP_AUDIO` is advertised from the manifest permission (like `NET` and
`SECRETS`), so an app is told whether audio is available to it before calling.
`mos_manifest.c` already accepts `"audio"` (`{"audio", MOS_PERM_AUDIO}`) and
`tools/mospkg/mospkg.py` already lists it in `PERMISSIONS`; no change was
needed there. `mos_audio_init()` is already called once from `app_main.c`.

## Path rules (`audio_play`)

Same rules as the storage group:

- `song.mp3`, `music/a.mp3` — app data directory (`<sd>/metalio/e-ink/apps/<id>/data`).
- `shared/books/a.mp3` — read-only shared library (`<sd>/metalio/e-ink/shared`).
  No permission is needed, exactly like `shared_read`. The bare `shared`/`shared/`
  and `..`, `//`, `\`, `:` etc. are rejected.
- `user/books/a.mp3` — shared user area; needs `"user-read"` (read-only use).
  Without it: `MOS_ERR_DENIED`. Bare `user` and `user/` are invalid (a file path
  cannot be the area root).

Invalid paths (empty, absolute, `..`, `a/./b`, `a//b`, backslashes, unknown
`flags` bits) return `MOS_ERR_INVALID` without reaching the service.

## `audio_info`

Fills `state`, `position_ms`, `duration_ms`, `source_rate` (decoder rate),
`output_rate` (I2S bus rate), `route` (ABI 0/1; chip mode 3, BT receive, reports
as BT 1), `volume` and `track`.

- `state`: `PLAYING`, `PAUSED`, `ERROR` when idle with a service error text, else
  `IDLE`. The service keeps its last error until a successful play, so `ERROR`
  can outlive the failed file until the next `audio_play`.
- `track` is a bounded runtime copy of the path the app passed to the last
  successful `audio_play` (valid while the app is bound; cleared on release).
  Nothing in the service is touched, and a failed play does not replace it.

## Error mapping

| service | ABI |
|---|---|
| `MOS_AUDIO_OK` | `MOS_OK` |
| `MOS_AUDIO_EBUSY` | `MOS_ERR_BUSY` |
| `MOS_AUDIO_EINVAL` | `MOS_ERR_INVALID` |
| `MOS_AUDIO_ENOENT` (no SD card/file) | `MOS_ERR_IO` |
| `MOS_AUDIO_EIO` (read/decode/I2S) | `MOS_ERR_IO` |
| `MOS_AUDIO_ERR` (generic) | `MOS_ERR_IO` |
| `MOS_AUDIO_ENOTREADY` | `MOS_ERR_UNSUPPORTED` |
| `MOS_AUDIO_EUNSUPPORTED` | `MOS_ERR_UNSUPPORTED` |

Failures log `operation=audio stage=<play|pause|...> result=error rc=<code>`.

## Interface needs (maintainer)

1. **Blocking clash in the public headers.** `sdk/include/mos_api.h` (ABI 2.3)
   and `os/interfaces/mos_audio.h` both define `MOS_AUDIO_ROUTE_LOCAL` and
   `MOS_AUDIO_ROUTE_BT` at file scope with different values (ABI 0/1 vs chip
   modes 1/2). Any TU that includes both fails with *redeclaration of
   enumerator* — including `os/main/app_main.c` and `services/audio/
   mos_audio.c`, so the clean firmware build stops in the audio component.
   `mos_abi.c` works around it locally by renaming the service-side constants
   around its include. The real fix is to rename the service enum (suggested:
   `MOS_AUDIO_CHIP_ROUTE_LOCAL/BT/BT_RECEIVE`, keeping the ABI names for apps);
   then the local `#define` shim in `mos_abi.c` can go.
2. **Struct ordering in `sdk/include/mos_api.h`.** The ABI 2.3 audio group sits
   before the ABI 2.2 `text_area_ex` field, above the "appended fields go below
   this line" marker. Appending in the middle shifts `text_area_ex`'s offset, so
   an app built against the 2.2 header would misread it (`MOS_HAS_FIELD` is
   offset-based). Fine while firmware and apps are rebuilt together; to keep the
   append-only promise, move the audio block below `text_area_ex`.
3. Nothing else is missing on the service side: play/pause/resume/stop/seek,
   volume, route, loop and the status snapshot cover the whole ABI group.
   `mos_audio_status_t` does not expose the current file path; the runtime keeps
   its own bounded copy instead, so no service change is required unless the
   shell also wants the path (e.g. a now-playing label from the service).

---

# ABI reading context (P1-02)

_2026-12-16. Appends one field at the END of `struct mos_api`, after
`text_area_ex` (not in the audio group and not before `text_area_ex`). Existing
field offsets are unchanged._

| item | contract |
|---|---|
| capability bit | `MOS_CAP_READING_CONTEXT = 1ull << 14` (after existing bit 13) |
| field | `mos_result_t (*reading_context_get)(void* host, mos_reading_context_t* out, uint32_t out_size)` |
| permission | manifest `"user-read"` or `"user-write"` (write implies read); no new manifest permission. Cap is advertised only for those apps. |
| denial | `MOS_ERR_DENIED`, log `operation=reading_context stage=permission result=denied` |
| snapshot | `mos_reading_context_t`, version 1, fully owned bounded arrays; no pointers into app/reader state |
| active | `MOS_READING_CTX_ACTIVE`; closed query returns `MOS_OK` with flag clear and all fields zeroed |
| units | chapter index 0-based native reading chapter; page 1-based within current chapter; percent_x10 0..1000; offset 0-based Unicode scalar offset in extracted chapter text; unknown flagged, numerical unknown = -1 while active |
| quote | `mos_reading_context_set_quote()` publisher hook, default empty until P2-04 selection UI; clears on page/chapter/book change and close/failure |
| store | `os/components/runtime/mos_reading_context.c`, public C hook `os/interfaces/mos_reading_context.h`; reader/shell publish, no LVGL/vendor types |
| identity | optional sibling `<book>.book.json`; reader resolves/ensures under `user/books/`; malformed/unsupported/existing sidecars are never rewritten; safe temp+rename; failure leaves ID unavailable |

`mos_abi.c` fills the field in `mos_abi_init()` via `abi_reading_context_get()`;
`recompute_caps()` adds the cap from `user-read`/`user-write`.
`mos_abi_set_ui_group()` does not touch it (runtime-owned). `host_test/run.sh`
compiles `mos_reading_context.c` and `host_test/test_reading_context.c`.

EPUB caveat: native `BookSession::ChapterIndex()` is a reading-chapter index;
P1-02 does not prove it equals the 0-based OPF `itemref` spine index used by
`book.json` §6. Read-along spine mapping is therefore not claimed yet; offset
is published as unknown (-1) because the native session exposes content-block
byte anchors, not the Unicode scalar offset convention of `book.json`.

Details and consumer example: `docs/READING-CONTEXT.md`.

---

# ABI typed intents (P1-05)

_2026-12-16. Appends four fields at the END of `struct mos_api` after
`reading_context_get`; existing offsets remain unchanged._

| item | contract |
|---|---|
| capability bit | `MOS_CAP_INTENTS = 1ull << 15` after `MOS_CAP_READING_CONTEXT` (14); advertised when the intent store mutex is initialized |
| fields | `intent_submit(host, const mos_intent_t*, size, uint32_t* id)`, `intent_status(host, mos_intent_result_t*, size)`, `intent_take(host, request_id, mos_intent_t*, size)`, `intent_finish(host, request_id, outcome)` |
| payload/result | version 1, `struct_size` exact; bounded fixed arrays only (no pointers/callbacks); word/definition/draft never silently truncated |
| actions | open/create daily note (`YYYY-MM-DD` validated), open note/attachment (public `user/` path), open book at chapter/quote, attach voice note to context, lookup word, create Flashcards draft (word/front + definition/back + suggested deck + optional P1-02 source snapshot), open file with default handler, dial, open SMS thread; dial/SMS are UI-confirmation intent targets only, never automatic network/call |
| state | single bounded in-flight request: IDLE -> QUEUED -> ROUTING (shell UI pump) -> HANDLER -> terminal DONE; monotonic nonzero request id guards stale take/finish/status; BUSY/INVALID/DENIED/UNSUPPORTED/UNAVAILABLE/CANCELLED/FAILED deterministic |
| routing | fixed first-party owner per action; app target is used only when installed AND its optional validated manifest `"intents"` array declares the action AND handler permissions allow; unrelated declarations never route or steal drafts; built-in Reader is the native open-book target |
| lifecycle | source release while QUEUED cancels; ROUTING survives shell navigation; handler release without finish cancels; no orphan pending; native submit seam in `os/interfaces/mos_intents.h` |
| reader return | shell suspends exact book/page snapshot (path/chapter/page, saved progress) across Reader close/app-root cleanup; restores on Flashcards handler Save/Cancel/launch failure using existing reader API; see `docs/INTENTS.md`/report for open-book chapter/quote seek gap |

`mos_manifest.c` accepts optional `"intents"` array of known action names
(unknown/wrong type/duplicate rejected); `mos_registry.c` stores validated bits
per app record. `host_test/run.sh` compiles `mos_intents.c` and
`host_test/test_intents.c`. Simulator/mock/sample parity is in `sim/sim_api.c`,
`sdk/host/{mock_host.h,mos_host.c}` and `sdk/samples/intents/`.

---

# ABI Notes/Vault notebook handoff (P1-05b)

_2026-12-17. Additive only: no `struct mos_api` field/offset changes; one new
capability bit, two action ids and two flag bits within the existing intent
payload._ Rationale for new actions instead of flags on `open-path`/
`open-daily-note`: existing Notes packages already declare those actions and
finish immediately after opening, so flags alone would bounce a return-enabled
edit back to Vault before the user can edit. Old handlers must fail honestly.

| item | contract |
|---|---|
| capability | `MOS_CAP_INTENT_NOTE_HANDOFF = 1ull << 20`, appended after `MOS_CAP_AUDIO_QUEUE` (19), set with `MOS_CAP_INTENTS` when the intent store is ready. No new API field. |
| actions | `MOS_INTENT_EDIT_NOTE` (10, manifest `edit-note`, `path` must resolve to `user/notes/...md` with a non-empty `.md` leaf, nested folders allowed) and `MOS_INTENT_EDIT_DAILY_NOTE` (11, manifest `edit-daily-note`, validated `date` -> exact `user/notes/YYYY-MM-DD.md`). Fixed owner `notes`; source and handler both need `user-write`. |
| flags | `MOS_INTENT_FLAG_CREATE_NEW = 1u << 1` (EDIT_NOTE only: target may be missing; host never creates/prefills it, Notes creates it only on save, existing files are not overwritten); `MOS_INTENT_FLAG_RETURN_TO_ORIGIN = 1u << 2` (EDIT_NOTE/EDIT_DAILY_NOTE only). Old actions reject both; unknown flag bits reject; native submit rejects the new actions with `MOS_ERR_UNSUPPORTED` (flags on old actions are invalid). |
| deferred finish | With RETURN_TO_ORIGIN, Notes takes the payload and keeps the request pending through the edit session; it finishes exactly once: Save/back or successful close = `OK`, Cancel/close without save = `CANCELLED`, open/save failure = `FAILED`. Runtime close-without-finish also cancels. Existing non-return intents keep immediate-open behavior. |
| shell return | On terminal, the shell closes the handler and relaunches the dispatch `source_id` as an installed app (fresh launch), or falls back to Home with an honest message if the source is gone or launch fails. Handler launch failure with the flag also returns. Explicit Home/other navigation abandons the return. Native Reader return is unchanged and applies only to its existing flow. |
| validation | One in-flight request, stale ids, BUSY, fixed owner, handler manifest declaration and permissions are unchanged; the new actions cannot be submitted by unrelated apps, routed to old Notes (UNAVAILABLE), or taken/finished by a non-owner declaration. No data write/auth bypass in the host: Notes owns all file writes. |
| tests | `host_test/test_intents.c` adds flag/action gating, notebook path validation, source/handler permissions, old-handler fallback, deferred finish/cancel/failure/close and native rejection. `shell/preview/harness` adds the `intents-selftest` executable (real `mos_shell.c` + `mos_intents.c` with host stubs) for return on OK/CANCELLED/FAILED, close, launch failure, missing-source Home fallback, non-return behavior, old-handler fallback and unchanged native Reader return. |

Consumer contract and exact Notes/Vault timing: `docs/INTENTS.md` section 5.
Simulator/mock/sample parity for the new actions/flags is implemented with the
same validation: `sim/sim_api.c`, `sdk/host/{mock_host.h,mos_host.c}` and
`sdk/samples/{intents,intents_handoff}` advertise the capability and
accept/reject the new actions/flags like the runtime.

---

# Safe storage replacement and recovery (P1-08)

_2026-12-16. No ABI struct change, no new capability bit, no new runtime
export: the existing permission-checked `api->file_rename()` wrapper now
implements safe existing-destination replacement and recovery._

| item | contract |
|---|---|
| app API | unchanged: write complete sibling temp, close, `file_rename(temp, target)`; never unlink/truncate live target; do not create `.mosrep.*` names |
| new destination | legacy rename-to-new for files and directories; destination-absent directory renames unchanged |
| existing regular destination | journal in bounded fixed slots `<sd>/metalio/e-ink/.mosrep.journal.0..3` (O_EXCL, single write, fsync, close checked), then rename target -> sibling `.mosrep.<name>.backup`, validate old size/CRC, rename source -> target, cleanup backup then journal |
| directories | existing directory destination -> `MOS_ERR_UNSUPPORTED`, both left unchanged; no directory replacement |
| failures | pre-mutation failures leave target/source untouched; post-move failures restore backup or retain backup+journal and return `MOS_ERR_IO`; source temp is never deleted by the runtime |
| recovery | bounded 4-slot scan at app bind and before pending storage access; no directory scan. Target missing -> restore validated backup; target old/new -> clean owned artifacts; invalid/conflicting backup -> retain + report IO |
| ownership | journal validated by magic/version/size/CRC/paths; backup validated against journaled old size/CRC. Foreign/malformed reserved-name files are never deleted/claimed; reserved collisions fail explicitly; valid owned backup/journal hidden/protected from app access |
| serialization | one runtime mutex per replacement/recovery; no app callback runs while held; source/target CRC uses fixed 1 KiB buffer; all large path/journal/CRC buffers are in one ~3864-byte bounded BSS workspace protected by that mutex (no large task-stack frames; emulator diagnostic fixture arrays are separate 2048-byte statics outside release) |
| durability | journal fsync checked before mutation, but FAT gives no transactional directory/power-loss atomicity; a successful return guarantees complete new target subject to card/FAT integrity, not full power-loss transactionality; card/FAT corruption or external removal of both target and backup cannot be solved |
| files | `os/interfaces/mos_storage_replace.h`, `os/components/runtime/mos_storage_replace.{c,h}`, `mos_abi.c` wrapper/dir_list/init/bind hooks, `mos_paths.c` host symlink containment, `host_test/test_storage_replace.c`, `sdk/samples/storage_replace/`, `sim/scripts/storage_replace.script`, `docs/SAFE-SAVE-REPLACEMENT.md` |

Emulator diagnostic (opt-in compile-time, absent from release):
`MOS_STORAGE_REPLACE_EMU_DIAG=1 idf.py -B build/p108diag build` then run
`tools/emu/run.sh --build-dir p108diag --expect "operation=storage_replace stage=emu_diag result=PASS"`
on a fresh SD.

---

# ABI audio session (P1-03a)

_2026-12-17. Appends five fields at the END of `struct mos_api` after
`intent_finish`; existing offsets remain unchanged. Service contract:
`os/interfaces/mos_audio_session.h`; policy: `docs/AUDIO-SESSIONS.md`._

| item | contract |
|---|---|
| capability bit | `MOS_CAP_AUDIO_SESSION = 1ull << 16`, advertised with `MOS_CAP_AUDIO` when manifest `"audio"` is present |
| permission | manifest `"audio"` AND both `MOS_CAP_AUDIO` / `MOS_CAP_AUDIO_SESSION`; denial returns `MOS_ERR_DENIED`, logs `operation=audio_session stage=permission result=denied` |
| fields | `audio_play_session(host, path, title, source, flags)`, `audio_session_info(host, out, out_size)`, `audio_restore_music(host)`, `audio_next(host)`, `audio_prev(host)` |
| snapshot | `mos_audio_session_t` version 1, exact `struct_size`/`out_size`; owned bounded arrays `title[128]`/`path[512]`/`error[64]`; source (`NONE/MUSIC/BOOK/VOICE`), observed state (`IDLE/PLAYING/PAUSED/STARTING/ERROR`), route (`LOCAL/BT`), volume 0..100, position/duration ms, interruptions (`CALL/RING/RECORD`), monotonic revision, reserved next/prev counters (always 0), flags (`USER_PAUSED`, `MUSIC_REMEMBERED`, `INTERRUPTED`, `ENDED`) |
| validation | `audio_session_info`: NULL/short/size mismatch -> `MOS_ERR_INVALID`; version != 1 -> `MOS_ERR_UNSUPPORTED`; output untouched on error; `MOS_OK` idle snapshot is source NONE/state IDLE; validation failure preserves prior state |
| observed state | accepted play/restore reports `STARTING` until decoder generation acknowledgement; decoder success -> PLAYING/PAUSED; open/header/decode failure -> ERROR with source/title/path retained and `error[]` text; stale open/error/EOF results after replacement/stop rejected; no state mutex held across open/AT/flush |
| play | `path` uses existing `audio_play` rules (app-relative/shared/user); `title` NULL/"" derives basename; flags only `MOS_AUDIO_LOOP`; VOICE/WAV -> `MOS_ERR_UNSUPPORTED` until P1-04; replaces active source; Book remembers Music path/position; starting Music clears remembered entry; `MOS_ERR_BUSY` during interruption |
| restore | `audio_restore_music` restores remembered Music at saved position preserving current route/volume and remembered user-pause state; starts observed STARTING; `INVALID` when none, `BUSY` interrupted, IO when file/SD missing (entry retained) |
| next/prev | reserved but disabled in P1-03a: `MOS_ERR_UNSUPPORTED`, no state/counter mutation; superseded by the P1-03c owned queue (same UNSUPPORTED result while no queue is set) |
| route restore | ended interruption route restore enqueues `resume_after`; RESUMED/decoder resume waits for backend apply success; queue failure or chip-mode failure marks honest ERROR (no fake PLAYING) |
| legacy | existing eight `audio_*` fields unchanged; legacy `audio_play` records source Music with basename-derived title; `audio_info` still mirrors session track/state; `mos_audio_pause/resume/stop/seek` use same service session transitions |
| files | `services/audio/mos_audio.c`, `mos_audio_backend.{c,h}`, `mos_audio_session_model.{c,h}`, `os/interfaces/mos_audio_session.h`, `sdk/include/mos_api.h`, `mos_abi.c`, `host_test/mos_audio_mock.*`, `host_test/test_audio_session_extra.inc`, `services/audio/host_test/test_audio_backend.c`, simulator `sim/sim_api.c`, sample `sdk/samples/audio_session/`, `sim/scripts/audio_session.script` |

Shell control-centre now-playing UI is P1-03b (not in this slice).

---

# ABI public local-date/time snapshot (P1-09)

_2026-12-17. Appends one field at the END of `struct mos_api` after
`audio_prev`; every existing field/offset is unchanged. Service contract:
`os/interfaces/mos_time_snapshot.h`; details: `docs/TIME-SNAPSHOT.md`._

| item | contract |
|---|---|
| capability bit | `MOS_CAP_LOCAL_TIME = 1ull << 17` after `MOS_CAP_AUDIO_SESSION` (16); advertised by runtime for every app (core service) |
| field | `mos_result_t (*local_time_snapshot)(void* host, mos_local_time_snapshot_t* out, uint32_t out_size)` after `audio_prev` |
| snapshot | `mos_local_time_snapshot_t` version 1, owned scalars; `valid`, clamped `offset_min` (-840..840), `utc_epoch` int64, local Gregorian fields + `weekday` (0=Sunday) |
| validation | NULL/short/size mismatch -> `MOS_ERR_INVALID`; wrong version -> `MOS_ERR_UNSUPPORTED`; cap absent -> `MOS_ERR_DENIED`; output untouched on error |
| clock policy | UTC <= 0 unset, or local date outside 1970..2099/overflow -> `MOS_OK`, `valid=0`, zero date fields; never invented today; extreme epochs overflow-guarded |
| query | service samples UTC and persisted/defaulted/clamped `locale.tz_offset_min` once; shared pure builder (`services/mos_time_snapshot.c`) reuses existing civil core; no libc process TZ side effects; native `time_epoch()` unchanged |
| parity | runtime wrapper `abi_local_time_snapshot`, controllable host stub, SDK logger/mock, executable simulator callback + `sdk/samples/local_time`; runtime test include/call to wire in frozen `test_main.c`: `#include "test_time_snapshot_extra.inc"` and `test_time_snapshot(argv[3]);` (after `test_audio_session(argv[3]);`) |



---

# ABI microphone capture (P1-04)

_2026-12-17. Appends four fields at the END of `struct mos_api` after
`local_time_snapshot`; existing offsets remain unchanged. Service contract:
`os/interfaces/mos_audio_microphone.h`; policy/details:
`docs/MICROPHONE-WAV.md`._

| item | contract |
|---|---|
| capability bit | `MOS_CAP_MICROPHONE = 1ull << 18` after `MOS_CAP_LOCAL_TIME` (17); advertised only when manifest `"microphone"` is granted AND `mos_audio_capture_ready()` is true (service capture worker initialized) |
| permission | new manifest `"microphone"` (separate from `"audio"`), validated by `tools/mospkg/mospkg.py` and `mos_manifest.c` (`MOS_PERM_MICROPHONE = 1u << 11`); capture additionally needs `"user-write"` and a public `"user/..."` path |
| fields | `audio_mic_start(host, path, flags)`, `audio_mic_info(host, out, out_size)`, `audio_mic_pause(host, paused)`, `audio_mic_stop(host)` |
| snapshot | `mos_microphone_info_t` version 1, exact `struct_size`/`out_size`; owned scalars/fixed arrays; `state` (`IDLE/RECORDING/PAUSED/FINISHED/ERROR`), `flags` (`MUTED`), `elapsed_ms`, `max_ms` (30 min), `level` (last-block peak), `path[512]`, `error[64]`; FINISHED/ERROR retained until next start |
| validation | `audio_mic_info`: NULL/short/size mismatch -> `MOS_ERR_INVALID`; version != 1 -> `MOS_ERR_UNSUPPORTED`; output untouched on error; wrapper permission/cap absent -> `MOS_ERR_DENIED` and log `operation=microphone stage=permission result=denied` |
| start | `path` must begin `"user/"` and resolve inside the public user area (runtime `target_path` with write=true); `flags` must be 0; `OK`, `DENIED` (permission/cap/user-write), `INVALID` (path/flags), `BUSY` (capture active or CALL/RING owns mic), `IO` (no SD/storage/destination exists), `UNSUPPORTED` (service absent) |
| capture ownership | service owns the WAV file: canonical 16 kHz mono signed 16-bit PCM RIFF/WAVE (format tag 1), 30-minute cap (57,600,000 PCM bytes + 44-byte header), transactional sibling `.<name>.part` temp -> rename; never overwrites existing destination; partial temp ignored on failure |
| arbitration/cleanup | start pauses playback via RECORD interruption; refused during CALL/RING and while active; call mute writes silence (`MUTED` flag); auto-finalize on explicit stop, app release/hide/close (`mos_abi_release_app` hook only for the owning app), system suspend (`mos_runtime_suspend`), call/ring beginning and the duration cap; no background recording, no recording after app close |
| playback | Voice uses the P1-03a audio group/session (`audio_play_session` with `MOS_AUDIO_SOURCE_VOICE`, `"audio"` gating); canonical WAV plays `STARTING` -> `PLAYING`/`PAUSED`/ERROR; malformed/unsupported WAV -> observed ERROR with bounded text; raw headerless PCM unsupported; no service queue/next/prev added |
| legacy | existing audio/playback fields and MP3 Music/Book paths unchanged; Voice no longer returns `UNSUPPORTED` for a valid WAV request |
| files | `sdk/include/mos_api.h`, `services/audio/mos_audio{,_wav,_wavrec}.{c,h}` + `CMakeLists.txt`, `os/interfaces/mos_audio_microphone.h`, `mos_abi.c`, `mos_manifest.{c,h}`, `mos_runtime.c`, `tools/mospkg/mospkg.py`, `sdk/host/{mock_host.h,mos_host.c}`, `sim/sim_api.c`, `sdk/samples/{microphone,audio_session}`, `sim/scripts/microphone.script`, host tests (`services/audio/host_test/test_audio_wav.c`, `os/components/runtime/host_test/test_microphone_extra.inc` + `test_main.c`/`mos_audio_mock.*`/`test_audio_session_extra.inc`), `docs/MICROPHONE-WAV.md` |
| runtime tests | `test_microphone(argv[3]);` wired into `test_main.c`; companion `test_audio_session_extra.inc` superseded its pre-P1-04 "Voice/WAV UNSUPPORTED" assertion with the accepted/ERROR contract |



# ABI audio queue (P1-03c)

_2026-12-17. Appends three fields at the END of `struct mos_api` after
`audio_mic_stop`, plus one capability bit at the end of the capability enum;
every existing field/offset is unchanged. Service contract:
`os/interfaces/mos_audio_session.h`; policy/details:
`docs/AUDIO-QUEUE.md`._

| item | contract |
|---|---|
| capability bit | `MOS_CAP_AUDIO_QUEUE = 1ull << 19` after `MOS_CAP_MICROPHONE` (18); advertised with the `audio` permission only when `mos_audio_session_queue_ready()` is true (old/P1-03a hosts do not advertise it) |
| permission | manifest `"audio"` AND `MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION | MOS_CAP_AUDIO_QUEUE`; denial returns `MOS_ERR_DENIED` and logs `operation=audio_queue stage=permission result=denied` |
| fields | `audio_queue_set(host, const mos_audio_queue_t* queue, uint32_t queue_size, uint32_t source, uint32_t flags)`, `audio_queue_start(host, source, index)`, `audio_queue_info(host, out, out_size)` |
| input/snapshot | `mos_audio_queue_t` version 1, exact `struct_size/queue_size`: count 0..16, start_index < count when non-empty, reserved flags 0, `paths[16][512]` and `titles[16][128]` (empty title derives basename; paths use audio_play rules resolved/contained in the runtime and copied by the service — no pointer/callback/poll survives). `mos_audio_queue_info_t` version 1, exact `struct_size/out_size`: active source, count, index, reserved flags |
| validation | `audio_queue_info`: NULL/short/size mismatch -> `MOS_ERR_INVALID`, wrong version -> `MOS_ERR_UNSUPPORTED`, output untouched on error. `audio_queue_set`: invalid size/version/count/index/flags/path/title -> `MOS_ERR_INVALID`, VOICE -> `MOS_ERR_UNSUPPORTED`, interruption -> `MOS_ERR_BUSY`; entries validated before any replacement (no partial queue); runtime resolves each entry through `audio_path` and allocates a temporary resolved copy (`MOS_ERR_NOMEM` on allocation failure) |
| semantics | set replaces/clears one source's owned queue (MUSIC/BOOK) and records the current index but never starts/stops playback; `audio_queue_start` starts the indexed entry and replaces the active source; direct `audio_play_session`/`audio_play` of a source clears that source's queue; VOICE is single-source and has no queue; a missing/unopenable entry accepted then observed `ERROR` with metadata/bounded text and failed index retained (never silently skipped) |
| next/prev/EOF | existing `audio_next`/`audio_prev` now perform owned-queue transitions: UNSUPPORTED with no queue/VOICE, BUSY during interruption, INVALID at the boundary, OK accepted and increments `next_request`/`prev_request`; EOF advances automatically in the service decoder to the next owned entry and the last-entry EOF ends as before — no app callback or poll |
| remembered Music | owned Music queue entries/index, title/path and position survive a Book replacement and `audio_restore_music`; interruption, `USER_PAUSED`, route/volume and bounded bypass policy unchanged; queue memory is in audio-service RAM and survives app unload |
| shell | `shell_shade.c` now-playing card shows Prev/Next only when the native queue hooks/`mos_audio_session_queue_info` exist and work; empty/single-entry queues and boundaries disable them; old hosts keep the honest caption. SE-002 poll/interruption semantics are intentionally unchanged |
| files | `sdk/include/mos_api.h`, `sdk/abi_symbols.txt`, `sdk/README.md`, `os/interfaces/mos_audio_session.h`, `services/audio/mos_audio.c`, `services/audio/mos_audio_session_model.{c,h}`, `services/audio/host_test/{run.sh,test_queue_model.c}`, `os/components/runtime/{mos_abi.c,host_test/*}`, `sdk/host/{mock_host.h,mos_host.c}`, `sdk/samples/audio_session/audio_session.c`, `sim/sim_api.c`, `sim/README.md`, `sim/scripts/audio_session.script`, shell preview harness, `docs/AUDIO-QUEUE.md`, `docs/AUDIO-SESSIONS.md`, `docs/NOW-PLAYING-SHELL.md` |
| runtime tests | new `test_audio_queue(argv[3])` in `test_audio_session_extra.inc` wired after `test_audio_session` in `test_main.c`; old-host cap/field fallback, validation, set/start/next/prev/EOF, ERROR retention, call busy, remembered Music across Book/restore, app unload, queue replacement/clear and counters |

Old host fallback: `MOS_HAS_FIELD(&old, audio_queue_set)` is false for shorter
tables; removing `MOS_CAP_AUDIO_QUEUE` makes all three wrappers return
`MOS_ERR_DENIED`; `audio_next`/`audio_prev` keep returning
`MOS_ERR_UNSUPPORTED` with no mutation when no owned queue is set.

---

# Browser fetch fields (web_fetch)

_2026-12-21. Appended after `audio_queue_info` so a browser can ship as an app:
the plain `http_request_ex` transport never follows redirects, keeps no cookies
and returns no headers, so most sites (http->https, www., shorteners) cannot be
opened through it._

| item | contract |
|---|---|
| capability bit | `MOS_CAP_WEB_FETCH = 1ull << 22`, advertised with the `net` permission |
| permission | manifest `"net"` AND the cap; denial returns `MOS_ERR_DENIED` and logs `operation=web_fetch stage=permission result=denied` (`web_fetch_cancel`/`web_clear_session` are no-ops) |
| fields | `web_fetch(host, url, timeout_ms, flags, on_chunk, ctx, out, out_size)`, `web_fetch_cancel(host)`, `web_resolve_link(host, base_url, link, out, cap)`, `web_clear_session(host)` |
| result | `mos_web_fetch_result_t` version 1, exact `struct_size/out_size`: status, content, rx_bytes, elapsed_ms, redirects, truncated, `final_url[768]`, `content_type[128]`, `error[32]` |
| transport | `mos_net_fetch_get()` (services/net), through weak references in `mos_http.c` like the existing adapter: redirects, session cookie jar, text-only 2xx bodies, 1 MB cap (`TOO_LARGE` -> `MOS_OK` + `truncated`), same TLS/CA and plain-HTTP policy |
| errors | OK; IO (non-2xx, unsupported content, redirect loop, TLS/DNS/connect; `error` names it); TIMEOUT; DENIED; BUSY (cancelled, `on_chunk` returned false, or another fetch running); INVALID; UNSUPPORTED (version, or any `flags` bit, including the reserved `MOS_WEB_FETCH_ALLOW_CSS`); NOMEM |
| concurrency | one app fetch at a time (`s_task_lock`); the net layer's jar and cancel token are single-session. The shell's built-in Web shares the jar and is not serialized against an app fetch |
| release | `mos_abi_release_app()` cancels a running fetch and clears the jar when the released app fetched |
| sim / SDK mocks | fields left NULL (no network there); apps see an old host |
| runtime tests | `test_web_fetch_extra.inc`, wired after `test_microphone` in `test_main.c`; net adapter faked in `mos_abi_stubs.c` |
