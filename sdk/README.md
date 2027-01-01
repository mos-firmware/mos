# mOS SDK (ABI 2)

The developer surface for mOS apps: one firmware, native app packages, full-speed
code, a curated but wide API — widgets for the common cases, a canvas for anything
custom.

**New here? Follow `docs/APP-DEVELOPMENT.md` in the `mos-apps` repository first. This page is the
reference.**

Status: **phase 1.** `include/mos_api.h` defines the ABI, `build_app.sh` compiles an
app for the Metalio (ESP32-S31, RISC-V), `sim/` renders apps and the shell on a
desktop, `host/mos_host.c` is the tiny call-logging harness, samples exercise the
ABI, and `tools/mospkg` builds and validates packages.

## What is here

| path | what it is |
|---|---|
| `include/mos_api.h` | the ABI: one append-only table of function pointers + widget/canvas/file calls |
| `abi_symbols.txt` | what the runtime must export; enforced by `build_app.sh` and `install-check` |
| `build_app.sh` | app compiler (esp32s31, freestanding PIC ELF, entry `mos_app_main`) |
| `host/mos_host.c` | 300-line stub API that prints every call; no LVGL, no display |
| `host/mock_host.h` | shared widget/filesystem/clock mock host for first-party app tests |
| `sim/` | LVGL 9.5 host simulator: 684×1216 1-bit frames to PNG, scripted input |
| `samples/hello` | smallest app: label, button, tap counter |
| `samples/intents` | typed-intent ABI consumer + fallback/handoff validation checks (simulator flow) |
| `samples/intents_handoff` | valid notebook-handoff `edit-note` submit/status/denial consumer (simulator flow) |
| `samples/audio_session` | service-owned audio session ABI consumer (simulator flow) |
| `samples/local_time` | public local-date/time snapshot ABI consumer (logger/simulator flow) |
| `samples/canvas_demo` | canvas drawing: frame, chart, polyline, hatch, text |
| `samples/editor_demo` | text area with caret and an atomic save to app storage |
| `tools/mospkg/mospkg.py` | `new`, `pack`, `inspect`, `install-check`, `icon` |

## Why ABI 2

The vendor ABI (1) exposed three widgets and no measurement, no caret, no per-key
events, no canvas — enough for a calculator, not for an editor or a reader. ABI 2
exposes what those apps actually need: text areas with caret/selection, font
measure/wrap, a 1-bit canvas with raw touch, app-scoped storage, a shared `user/`
area with permissions, tasks, settings.

Apps are **not sandboxed** (no MMU on ESP32-S31): they run at native speed in the same
address space. Permissions gate API access, not memory.

## ABI 2.1 (appended, feature-checked)

`struct mos_api` grew after `http_request`; `abi_version` stays 2 because the table is
append-only and `struct_size` is the guard. Apps must write
`if (MOS_HAS_FIELD(api, display_refresh)) …` before using any of these:

| field | what it does |
|---|---|
| `display_refresh(mode)` | ask for `MOS_REFRESH_FULL/PARTIAL/FAST/CLEAN` after content changes |
| `dir_create(path)` | create an app-relative folder (parents included, existing is OK) |
| `shared_read_at(path, off, buf, n, &read)` | random access into the read-only shared library |
| `secret_set/get/remove` | NVS-backed app secrets, gated by `MOS_CAP_SECRETS`, never enumerable |
| `font_count/font_name/font_available` | enumerate and feature-check font families |
| `http_request_ex(...)` | HTTP with status, timeout and streaming chunks (`MOS_CAP_NET`) |

Two payloads became explicit in 2.1: `MOS_EVENT_TOUCH` data is a
`mos_touch_event_t*` that now includes `phase` and `time_ms`, and a list click is
`MOS_EVENT_CLICK` with `data = const int32_t*` (row index).

## Exclusive file creation

Check MOS_CAP_FILE_EXCLUSIVE (bit 21) before passing MOS_FILE_WRITE |
MOS_FILE_CREATE | MOS_FILE_EXCLUSIVE to file_open. This exact combination
atomically creates a new writable file or returns NULL. A collision and an
I/O failure both return NULL. Never retry with ordinary creation on failure.
Older hosts may ignore the flag and truncate an existing file. This feature
adds no API table fields and leaves existing permission checks in effect.

## Reading context (appended at end, feature-checked)

`reading_context_get` is appended at the very END of `struct mos_api` (after
`text_area_ex`; never use a position inside the audio group or before
`text_area_ex`). It exposes the native mReader's current reading context:

```c
if (api->abi_version >= 2 && MOS_HAS_FIELD(api, reading_context_get) &&
    (api->caps & MOS_CAP_READING_CONTEXT) != 0 && api->reading_context_get != NULL) {
    mos_reading_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.version = MOS_READING_CONTEXT_VERSION;
    mos_result_t rc = api->reading_context_get(api->host_context, &ctx, (uint32_t)sizeof(ctx));
    /* rc == MOS_OK: ctx.flags & MOS_READING_CTX_ACTIVE tells active vs closed */
}
```

- Capability: `MOS_CAP_READING_CONTEXT` (`1ull << 14`), advertised only when the
  app holds manifest `"user-read"` or `"user-write"` (write implies read); no new
  manifest permission name. Both the permission and cap are required.
- The snapshot (`mos_reading_context_t`, version 1) is fully owned and bounded:
  `book_id[65]`, `title[129]`, `author[97]`, `chapter_title[129]`, `quote[257]`
  UTF-8 arrays (no pointers). Unknown fields are flagged (`MOS_READING_CTX_HAS_*`)
  rather than fabricated; `MOS_READING_CTX_TRUNCATED` marks truncation.
- Units: `chapter_index` 0-based native reading chapter; `page` 1-based page
  within the current chapter; `percent_x10` 0..1000; `offset` 0-based Unicode
  scalar offset in extracted chapter text. While active, unknown numeric fields
  are `-1`; when no book is open `flags` is 0 and all fields are zeroed.
- Return values: `MOS_OK` (including explicit no-active context), `MOS_ERR_DENIED`
  (permission/cap), `MOS_ERR_INVALID` (NULL/short/size mismatch; buffer
  untouched), `MOS_ERR_UNSUPPORTED` (unsupported snapshot version).
- Polling `revision` (monotonically advancing on any context change) and
  `flags` is sufficient; there are no async callbacks. Selected quote defaults
  to empty until selection UI exists; it clears on page/chapter/book change and
  close/failure.
- EPUB caveat: `chapter_index` is the native reading-chapter index; it is not
  yet proven equal to the 0-based OPF `itemref` spine index used by
  `book.json`, and the native reader currently reports `offset` unknown. Do not
  claim read-along spine mapping from this field yet.

Exact units, lifetime, flags, publisher hooks and consumer fallback details:
`../docs/READING-CONTEXT.md`.

## Typed public intents (appended at end, feature-checked)

`intent_submit`, `intent_status`, `intent_take`, `intent_finish` are appended
at the very END of `struct mos_api` after `reading_context_get` (P1-05). Check
`MOS_HAS_FIELD`, non-NULL and `MOS_CAP_INTENTS` (`1ull << 15`); an old shorter
table/missing cap/pointer keeps the existing fallback.

- Payloads/results are fixed owned arrays (version 1, exact `struct_size`); no
  caller pointers or callbacks survive a call. `word`/`definition`/draft
  strings are never silently truncated.
- Actions: open/create daily note, open note/attachment, open book at
  chapter/quote, attach voice note to context, lookup word, create Flashcards
  draft (word/definition/suggested deck + optional P1-02 source snapshot), open
  file with default handler, dial, open SMS thread, plus the Notes notebook
  handoff actions `edit-note` and `edit-daily-note`. Dial/SMS always target a
  UI confirmation path; the host never performs automatic call/SMS/network.
- Notebook handoff (capability `MOS_CAP_INTENT_NOTE_HANDOFF = 1ull << 20`,
  appended after `MOS_CAP_AUDIO_QUEUE`; no new API field): Vault/Calendar submit
  `edit-note` (path `user/notes/...md`, nested) or `edit-daily-note` (date)
  with `MOS_INTENT_FLAG_CREATE_NEW` (new note; file created only by Notes on
  save) and/or `MOS_INTENT_FLAG_RETURN_TO_ORIGIN`. Source and Notes handler both
  need `user-write`. With the return flag the request stays pending through the
  edit session; Notes finishes exactly once (Save/back = `OK`, Cancel/close =
  `CANCELLED`, open/save failure = `FAILED`), then the shell relaunches the
  originating app with a fresh launch or falls back to Home if it is gone or
  launch fails. Old Notes packages do not declare the new actions and yield
  the honest `UNAVAILABLE` fallback; old hosts lack the capability bit and
  reject the actions/flags. Full consumer contract: `../docs/INTENTS.md` §5.
- One request is in flight; `intent_submit` returns a nonzero request id,
  `MOS_ERR_BUSY` when one is active, `MOS_ERR_DENIED` outside the app's
  permission scope, and `MOS_ERR_INVALID`/`MOS_ERR_UNSUPPORTED` for malformed
  payloads. The shell UI pump routes all queued requests after the submit
  callback returns. Outcomes are deterministic: `OK`, `BUSY`, `INVALID`,
  `DENIED`, `UNSUPPORTED`, `UNAVAILABLE`, `CANCELLED`, `FAILED`.
- Optional install manifest field `"intents":["create-flashcard-draft", ...]`
  declares handler capability (unknown/wrong/duplicate entries reject the
  manifest). Fixed first-party owner routing means declarations alone cannot
  let an unrelated app receive private drafts; old apps without a declaration
  are not assumed to handle intents and yield the unavailable fallback.
- `intent_status` returns `request_id`/state/outcome so stale completions
  cannot masquerade as new requests. `intent_take`/`intent_finish` require the
  correct registered handler and matching active request id; stale ids return
  `MOS_ERR_INVALID` without touching new state.
- Native Reader/shell uses `os/interfaces/mos_intents.h`
  (`mos_intents_submit_native` and shell dispatch); Reader return state is
  saved explicitly across Reader close/app-root cleanup and restored on
  Save/Cancel. The notebook handoff actions/flags are app-to-app only and are
  rejected on the native seam. Exact contract, permission matrix, fallback
  texts, sample (`sdk/samples/intents`, `sim/run.sh intents`) and known gaps:
  `../docs/INTENTS.md`.

---

# Getting started (10 minutes, on Linux)

Requirements: the ESP-IDF RISC-V toolchain
(`~/.espressif/tools/riscv32-esp-elf/*/riscv32-esp-elf/bin/riscv32-esp-elf-gcc`),
`gcc`/`cmake` for the host parts, and the mOS source tree (its LVGL managed
component lives in `os/managed_components`). Nothing is downloaded at build time.

```sh
# 1. build the hello app for the device (2 s)
cd mos
sdk/build_app.sh -a sdk/samples/hello
#    -> sdk/samples/hello/build/hello.elf  (1872 B, entry mos_app_main, imports: memcpy)

# 2. run it against the stub API and watch the calls
cc -I sdk/include sdk/host/mos_host.c sdk/samples/hello/hello.c -o /tmp/mos_host
/tmp/mos_host

# 3. render the same app on the desktop simulator (first run builds LVGL, ~2 min)
sim/run.sh hello
#    -> sim/build/frames/hello-00.png ... hello-02.png  (684x1216, 1-bit)

# 4. package and validate it the way the device installs it
python3 tools/mospkg/mospkg.py pack sdk/samples/hello
python3 tools/mospkg/mospkg.py install-check sdk/samples/hello/hello.mospkg

# 5. start your own app
python3 tools/mospkg/mospkg.py new my-app -d ~/work
sdk/build_app.sh -a ~/work/my-app -n my-app
cc -shared -fPIC -O1 -I sdk/include ~/work/my-app/app.c -o /tmp/my-app.so
sim/build/mos_sim --app /tmp/my-app.so --out /tmp/frames --prefix my-app --app-id my-app
```

`sim/run.sh` only knows samples that live in `sdk/samples/` (it compiles them into
host `.so`s). For an app elsewhere, build the `.so` yourself:

```sh
cc -shared -fPIC -O1 -I sdk/include ~/work/my-app/app.c -o /tmp/my-app.so
sim/build/mos_sim --app /tmp/my-app.so --out /tmp/frames --prefix my-app --app-id my-app
```

---

# Build wrapper: `sdk/build_app.sh`

```
sdk/build_app.sh -a <app dir> [-o out.elf] [-c riscv32-esp-elf-gcc] [-W]
```

Compiles `<dir>/app.c` plus every other `*.c` directly in that directory into one
freestanding position-independent shared object.

- **Target**: `esp32s31`, `-mabi=ilp32f -march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_xesploop_xespv`
- **Flags**: `-nostdlib -nostartfiles -ffreestanding -fPIC -shared -fdata-sections
  -ffunction-sections -Wl,--gc-sections,-e,mos_app_main,--strip-all -fvisibility=hidden -Os`
  plus `-Wall -Wextra` (`-W`/`--werror` turns warnings into errors)
- **Include path**: `sdk/include` (computed from the script's own location)
- **Output**: `<dir>/build/<name>.elf` unless `-o` (name = dir name or `-n`)
- **Compiler lookup**: `-c`, else `$MOS_RISCV_GCC`, else the newest
  `~/.espressif/tools/riscv32-esp-elf/*/…`, else `riscv32-esp-elf-gcc` on `PATH`

Checks performed after linking (all failures exit 2 and delete the output):

1. the objects define `mos_app_main`;
2. the header is ELF32, `ET_DYN`, machine `RISC-V`, entry ≠ 0;
3. the entry address lies inside an executable `PT_LOAD` segment;
4. every undefined dynamic symbol is either `mos_*` or listed in
   `[runtime-exports]` of `sdk/abi_symbols.txt`.

Check 4 is the important one: a symbol the runtime cannot resolve is a crash at
launch, not a graceful load error. Adding `--allow-symbol NAME` overrides it for a
one-off experiment.

Example output:

```
compiler: ~/.espressif/.../riscv32-esp-elf-gcc
app:      hello (sdk/samples/hello)
abi:      2 (2.1 appended fields) (sdk/include/mos_api.h)
  cc  hello.c
  ld  hello.elf
entry:    mos_app_main @ 0x1c2 (PT_LOAD 0x00000000..0x00033a)
imports:  1 resolved by the runtime, 0 unresolved
size:     1872 bytes
sdk/samples/hello/build/hello.elf
```

## `sdk/abi_symbols.txt`

The contract between app and runtime (`#` comments, `[section]` headers):

| section | meaning |
|---|---|
| `[abi-metadata]` | ABI version/revision, table layout, calling convention, callback thread |
| `[abi-2.1-fields]` | the appended 2.1 fields, their caps, and what each must do |
| `[app-entry]` | `mos_app_main` — the linker entry, called with `argc=1`, `argv[0]=&mos_api` |
| `[app-optional]` | `mos_app_pause` / `mos_app_resume`, resolved if the app defines them |
| `[runtime-exports]` | symbols an app may leave undefined: compiler-emitted libc (`memcpy`, `memset`, `strlen`, …) and libgcc 64-bit helpers (`__divdi3`, …) |
| `[not-exported]` | deliberately out of the ABI: LVGL, printf/malloc, math, pthreads |

The runtime must resolve `[runtime-exports]` from its own address space (the firmware
already links newlib and libgcc, so this is mostly a table-registration job). Keep
LVGL and FreeRTOS out of the table — that is what lets the shell change without
rebuilding apps.

---

# Simulator: `sim/`

Headless LVGL 9.5 on the host, configured the way the device is: **1-bit colour
(`LV_COLOR_DEPTH 1`), 684×1216, I1 draw buffer, DPI 130**, Montserrat fonts. Frames
are written as 1-bit grayscale PNGs; input comes from a script. No window, no SDL, no
X server.

```sh
sim/run.sh                 # mock home + every sample -> sim/build/frames/
sim/run.sh home            # just sim/build/frames/home.png
sim/run.sh hello           # one sample (hello-00..02.png + hello-last.png)
sim/run.sh --rebuild       # wipe sim/build and rebuild LVGL
```

Frame names come from the scripts: `hello-00.png`, `canvas_demo-01.png`,
`editor_demo-02.png`, plus `<prefix>-last.png` after the script. `sim/build/frames`
is inside the git-ignored `build/` tree.

LVGL source: `MOS_LVGL=/path/to/lvgl` (a 9.5 checkout), else
`os/managed_components/lvgl__lvgl` in the repo, else `~/lvgl`. The firmware tree already
ships the managed component, so on Linux `sim/run.sh` uses that checkout — the same
code the device runs.

Direct use:

```sh
sim/build/mos_sim --home --out /tmp/frames --prefix home
sim/build/mos_sim --app /tmp/hello.so --script sim/scripts/hello.script \
    --out /tmp/frames --prefix hello --app-id hello --data /tmp/mos-data
```

Script commands (one per line, `#` comments):

| command | effect |
|---|---|
| `shot NAME` | write `<out>/NAME.png` |
| `tap X Y` | pointer press+release at screen coordinates (status bar included) |
| `text STRING` | type UTF-8 into the focused text area (quotes optional) |
| `key NAME` | `enter esc backspace tab left right up down home end delete pageup pagedown` or `char:<text>` |
| `wait MS` | advance timers (toasts, dialogs) |
| `exit` | stop the script |

The simulator provides the full ABI, including the 2.1 additions: labels, buttons,
lists (clicks carry the row index), text areas (caret, insert/replace), images,
canvases (touch events with phase and time), dialogs, toasts, fonts
(`font_load(size)` → Montserrat, plus `font_count/name/available`), measure/wrap,
app-scoped storage with `dir_create`, `shared_read_at`, app secrets under
`<data>/secrets/<app-id>.ini` (outside the app folder, so `file_*` cannot see them),
`display_refresh` (mode is recorded, every mode repaints a full frame), tasks
(pthreads), `reading_context_get` (deterministic closed/no-active snapshot with
the runtime's buffer/version validation; the simulator has no native mReader),
and scripted touch/keyboard input. `--data` persists between runs, which
is how `editor_demo` proves its save: run it twice and the note comes back.

## Safe save replacement (P1-08, no ABI change)

Existing `file_rename(from, to)` now replaces an existing regular destination
safely on both FAT and POSIX hosts. Apps keep the documented flow: write a
complete sibling temp (for example `.note.tmp`), close it, then call
`file_rename(temp, target)`; never unlink or truncate the live target to force
a rename. On failure the previous complete target remains in place, or is
kept as an owned recoverable sibling with a journal that recovery replays
before storage access after restart. Destination-absent file/directory renames
keep the legacy behavior; an existing directory destination returns
`MOS_ERR_UNSUPPORTED`. No new field or capability bit is required, so old apps
and old hosts stay compatible. Exact protocol, reserved names and FAT
durability limits: `../docs/SAFE-SAVE-REPLACEMENT.md`.

## What the simulator is not

- **No network**: `http_request` and `http_request_ex` return `MOS_ERR_UNSUPPORTED`
  and `MOS_CAP_NET` is off. Test networking on the device.
- **Secrets are plain text on disk** (`<data>/secrets/<app-id>.ini`). The isolation
  is the same as the device's — outside the app folder, never enumerable — but the
  real runtime uses NVS. Do not put real credentials in a sim run you keep.
- **No real refresh policy**: every frame is a full 1-bit bitmap. The device's
  partial/fast refresh and ghosting behaviour only exist on the panel.
- **No on-screen keyboard**: `show_keyboard` is recorded, not drawn (the shell owns
  the keyboard; keyboard input in scripts arrives through `text`/`key`).
- **No shared addresses**: the app is a host `.so` built from the same sources; the
  device ELF is what `build_app.sh` produces. Code that depends on rv32 quirks
  (types, alignment, no libc) must still be built with `build_app.sh` — the sim
  compiles with the host libc and will not catch those.
- **No gestures beyond tap**: drag/pinch are not scripted yet (canvas gets
  press/press-move/release events, but the script only exposes `tap`).
- Text is ASCII/Latin-1 (Montserrat); CJK needs the device font pack.

---

# Samples

| sample | shows |
|---|---|
| `hello` | `root/label/button/set_text/toast`, tap callback, `MOS_HAS_FIELD` guards |
| `canvas_demo` | `canvas` + `text_measure`/`font_load` + `canvas_clear/rect/line/text/commit`, touch redraw (counts a tap on `MOS_TOUCH_UP` via 2.1 `phase`) |
| `editor_demo` | `text_area` with caret (`get_cursor`/`set_cursor`), `get_text`/`set_text`, `focus`, `show_keyboard`, atomic save (`file_open`→`write`→`file_rename`), `font_count` in the status line, `dir_create` + a copy in `drafts/`, `display_refresh(MOS_REFRESH_CLEAN)`, `toast` |
| `audio_session` | service-owned background audio session (`audio_play_session`, `audio_session_info`, `audio_restore_music`, owned queue `audio_queue_set`/`audio_queue_start`/`audio_queue_info`, real `audio_next`/`audio_prev`, EOF advance) with observed STARTING/PLAYING/ERROR, source replacement, remembered Music queue/index, pause/resume and old-table/old-cap fallback checks |
| `microphone` | foreground microphone capture (`audio_mic_start`/`audio_mic_info`/`audio_mic_pause`/`audio_mic_stop`), permission/cap/old-table checks, snapshot validation, BUSY/INVALID paths, and Voice WAV playback via `audio_play_session` (STARTING/PLAYING, malformed -> ERROR) |

All samples are freestanding C: no libc, no LVGL, no math. They import only `memcpy`
(compiler-generated for struct copies), which the runtime exports.

## Service-owned audio session (appended at end, feature-checked)

`audio_play_session`, `audio_session_info`, `audio_restore_music`, `audio_next`
and `audio_prev` are appended at the very END of `struct mos_api` after
`intent_finish` (P1-03a). Check `MOS_HAS_FIELD`, non-NULL and both
`MOS_CAP_AUDIO` and `MOS_CAP_AUDIO_SESSION` (`1ull << 16`); both caps require the
manifest `audio` permission. Legacy `audio_play`/`audio_pause`/etc. remain
unchanged; `audio_play` now records the session source as Music with a
basename-derived title.

- `audio_play_session(path, title, source, flags)` starts/replaces the single
  service-owned active source (`MOS_AUDIO_SOURCE_NONE/MUSIC/BOOK/VOICE`).
  `MOS_AUDIO_SOURCE_VOICE` plays a canonical 16 kHz mono 16-bit PCM WAV
  (P1-04; malformed/unsupported files are observed `ERROR` with text, raw
  headerless PCM is unsupported). Book replaces Music and remembers the Music
  path/position; starting Music clears the remembered entry. `flags` accepts
  `MOS_AUDIO_LOOP` only. Accepted requests report observed state `STARTING`
  until the decoder acknowledges the generation, then `PLAYING`/`PAUSED` or
  `ERROR` (owned error text). Validation failures preserve prior state.
  Playback continues across app switches and is busy during call/ring/record.
- `audio_session_info(out, out_size)` returns an owned bounded snapshot
  (`mos_audio_session_t`, version 1): source, observed state
  (`IDLE/PLAYING/PAUSED/STARTING/ERROR`), route (`LOCAL/BT`), volume,
  position/duration, active interruption bits, monotonic `revision`,
  `next_request`/`prev_request` counters (accepted owned-queue transitions; 0
  while no queue is set), flags (`USER_PAUSED`, `MUSIC_REMEMBERED`,
  `INTERRUPTED`, `ENDED`), bounded `title[128]`/`path[512]` and `error[64]`.
  Caller zeroes, sets `struct_size`/`version` and
  passes `sizeof(out)`. NULL/short/size mismatch -> `MOS_ERR_INVALID`; wrong
  version -> `MOS_ERR_UNSUPPORTED`; output is untouched on error. `MOS_OK` with
  source `NONE` and state `IDLE` is the explicit idle session; `ERROR` keeps
  source/title/path useful.
- `audio_restore_music()` restores remembered Music at its saved position,
  keeping current route/volume; `INVALID` when none is remembered, `BUSY`
  during an interruption, IO when the file/SD is gone. It also starts in
  observed `STARTING`.
- `audio_next()`/`audio_prev()` perform explicit owned-queue transitions
  (P1-03c): with no queue for the active source, or VOICE, or an old host they
  return `MOS_ERR_UNSUPPORTED` with no state/counter mutation; `BUSY` during an
  interruption; `INVALID` at the first/last boundary; `OK` otherwise. EOF
  advances to the next owned entry without an app callback or poll; the
  last-entry EOF ends as before. See the queue section below.
- Full arbitration/route/volume policy, simulator parity and the hardware device
  check: `../docs/AUDIO-SESSIONS.md`.

## Public local-date/time snapshot (appended at end, feature-checked)

`local_time_snapshot` is appended at the very END of `struct mos_api` after
`audio_prev` (P1-09). Check `MOS_HAS_FIELD`, non-NULL and
`MOS_CAP_LOCAL_TIME` (`1ull << 17`); an old shorter table/missing cap/NULL
keeps the existing UTC-only fallback. Native `time_epoch()` stays UTC-only.

- `mos_local_time_snapshot_t` (version 1, owned scalars only) carries
  `valid`, `offset_min` (fixed minutes east of UTC, clamped -840..840),
  `utc_epoch` (int64), and local Gregorian `year/month/day/hour/minute/second/
  weekday` (0 = Sunday).
- Query samples UTC and persisted clamped `locale.tz_offset_min` once. Valid
  local dates are 1970..2099. Clock unset (UTC epoch <= 0) or an out-of-range
  extreme returns `MOS_OK` with `valid=0` and zero date fields — never invented
  "today". No DST or timezone database; no process TZ side effects.
- Caller zeroes, sets `struct_size=sizeof` and `version=1`, passes
  `sizeof(out)`. NULL/short/size mismatch -> `MOS_ERR_INVALID`; wrong version ->
  `MOS_ERR_UNSUPPORTED`; missing cap -> `MOS_ERR_DENIED`; output is untouched
  on error.
- Full range policy, shared pure builder and host/mock/sim parity:
  `../docs/TIME-SNAPSHOT.md`; sample: `samples/local_time`.

## Microphone capture + WAV playback (appended at end, feature-checked)

`audio_mic_start`, `audio_mic_info`, `audio_mic_pause` and `audio_mic_stop`
are appended at the very END of `struct mos_api` after `local_time_snapshot`
(P1-04). Check `MOS_HAS_FIELD`, non-NULL and `MOS_CAP_MICROPHONE`
(`1ull << 18`). The capability is advertised only when the manifest grants the
new `microphone` permission (separate from `audio`) and the audio service's
capture worker is ready.

- `audio_mic_start(path, flags)` starts foreground, service-owned capture to a
  public `user/...` WAV destination. The app needs `microphone` **and**
  `user-write`; the runtime resolves/enforces the user-area path rules and the
  service receives the absolute SD path. `flags` must be 0. `OK`,
  `DENIED` (permission/cap/user-write), `INVALID` (path/flags), `BUSY`
  (capture active, or CALL/RING owns the mic), `IO` (no SD, destination/temp
  exists, storage failure), `UNSUPPORTED` (service absent).
- `audio_mic_info(out, out_size)` returns an owned
  `mos_microphone_info_t` (version 1): `state`
  (`IDLE/RECORDING/PAUSED/FINISHED/ERROR`), `flags`
  (`MOS_MICROPHONE_FLAG_MUTED`), `elapsed_ms`, `max_ms`
  (`MOS_MICROPHONE_MAX_MS` = 30 min), `level` (last-block peak),
  `path[512]` and `error[64]`. Caller zeroes, sets `struct_size`/`version`,
  passes `sizeof(out)`; NULL/short/size mismatch -> `INVALID`, wrong version ->
  `UNSUPPORTED`, output untouched on error.
- `audio_mic_pause(paused)` pauses/resumes the active capture without
  finalizing; `INVALID` when idle. `audio_mic_stop()` finalizes the WAV and is
  idempotent (`OK` when nothing is recording; `IO` if finalization failed).
- Capture is bounded and foreground-only: the capture writes a canonical
  16 kHz mono signed 16-bit PCM WAV (format tag 1; sibling `.<name>.part`
  temp, patched header + rename on finalize, never overwrites an existing
  file), pauses active playback through the RECORD interruption, is refused
  while CALL/RING owns the mic, records silence while the in-call mute is set,
  stops/finalizes automatically on app release, call/ring, suspend and the
  30-minute limit, and can leave a valid partial WAV with `ERROR` text after a
  storage failure.
- Voice playback uses the existing audio group/session
  (`audio_play_session(..., MOS_AUDIO_SOURCE_VOICE, flags)`, `audio` permission
  and caps) — not `microphone`. Only the canonical WAV above is accepted;
  malformed/unsupported files surface observed `ERROR` with bounded text. Raw
  headerless PCM playback is unsupported in v1. Exact contract, ownership,
  cleanup and device plan: `../docs/MICROPHONE-WAV.md`; sample:
  `samples/microphone`, simulator script `sim/scripts/microphone.script`.

## Service-owned audio queue (appended at end, feature-checked)

`audio_queue_set`, `audio_queue_start` and `audio_queue_info` are appended at
the very END of `struct mos_api` after `audio_mic_stop` (P1-03c). Check
`MOS_HAS_FIELD`, non-NULL and `MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION |
MOS_CAP_AUDIO_QUEUE` (`1ull << 19`); the queue cap is advertised with the
`audio` permission only on a host whose service implements the queue. Old /
P1-03a hosts keep the honest `UNSUPPORTED` next/prev behavior.

- `mos_audio_queue_t` (version 1, exact `struct_size`/`queue_size`): bounded
  `count` 0..16, `start_index`, reserved flags 0, `paths[16][512]` and
  `titles[16][128]`. Paths follow `audio_play` rules (app-relative, `user/...`,
  read-only `shared/...`); the runtime resolves/contains them and the service
  copies every entry. No pointer, callback or poll survives. `count == 0`
  clears that source's queue; `start_index < count` when non-empty. VOICE is
  single-source: set/start return `UNSUPPORTED` and its queue is always empty.
- `audio_queue_set(queue, queue_size, source, flags)` replaces/clears the owned
  queue for MUSIC/BOOK and sets the current index. It does **not** start or stop
  playback, is `BUSY` during an interruption and validates all entries before
  replacing anything. Direct `audio_play_session`/`audio_play` of a source
  clears that source's queue; set the queue first, then call
  `audio_queue_start()`.
- `audio_queue_start(source, index)` starts that owned entry, sets the current
  index and replaces the active source; accepted requests observe `STARTING`
  then `PLAYING`/`ERROR`. Missing/unopenable entries surface `ERROR` with the
  entry metadata and bounded `error[]` text and are not silently skipped.
  Returns `OK`/`INVALID`/`UNSUPPORTED`/`BUSY`/`IO`.
- `audio_queue_info(out, out_size)` returns an owned snapshot
  (`mos_audio_queue_info_t`, version 1): active `source`, `count`, `index`,
  reserved flags. Caller zeroes, sets `struct_size`/`version`, passes
  `sizeof(out)`; NULL/short/size mismatch -> `INVALID`, wrong version ->
  `UNSUPPORTED`, output untouched on error.
- Remembered Music keeps its owned queue entries, current index, title/path and
  position across a Book replacement and `audio_restore_music`; interruption,
  `USER_PAUSED`, route/volume and bounded bypass policy are unchanged. The queue
  lives in audio-service memory and survives app unload.
- Full bounds/policy/error matrix, old-host fallback, shell consumer and test
  gates: `../docs/AUDIO-QUEUE.md`. Sample: `samples/audio_session` (simulator
  script `sim/scripts/audio_session.script`, logger flow via
  `sdk/host/mos_host.c`).

## Browser fetch (appended at end, feature-checked)

`web_fetch`, `web_fetch_cancel`, `web_resolve_link` and `web_clear_session` are
appended after `audio_queue_info`. Check `MOS_HAS_FIELD`, non-NULL and
`MOS_CAP_WEB_FETCH` (`1ull << 22`, advertised with the `net` permission). This
is the built-in browser's fetch path: redirects are followed, a session cookie
jar is kept, and only a 2xx text body (html, xhtml, plain) up to 1 MB is
delivered. Use `http_request_ex` for APIs; use `web_fetch` for web pages.

- `web_fetch(url, timeout_ms, flags, on_chunk, ctx, out, out_size)` blocks:
  call it from a `task_spawn` worker. One fetch at a time (`BUSY` otherwise).
  `flags` must be 0; any bit (including the reserved `MOS_WEB_FETCH_ALLOW_CSS`)
  returns `UNSUPPORTED` on a host that does not implement it. The
  `mos_web_fetch_result_t` (version 1) reports status, final URL, redirects,
  Content-Type, bytes, `truncated` and a short `error` string.
- `web_fetch_cancel()` from any thread; call it before `task_join` in
  `mos_app_pause`. `web_resolve_link(base, link, out, cap)` gives a canonical
  absolute http(s) URL or `DENIED`/`INVALID`. `web_clear_session()` drops the
  cookies; the runtime also clears them when the app is released.
- The simulator and the SDK mock hosts leave these fields NULL (no network).
- Contract: `abi_symbols.txt` `[abi-web-fetch-fields]`,
  `../os/components/runtime/ABI-ADDITIONS.md`.

---

# Package tooling: `tools/mospkg/mospkg.py`

```
mospkg.py new <id> [-d DIR]     # app.c + manifest.json + icon.png + README.md + assets/
mospkg.py pack <dir> [-o FILE]  # zip with manifest + ELF + icon + assets
mospkg.py inspect <file>        # manifest, ELF summary, icon
mospkg.py install-check <file>  # what the device does at install time
mospkg.py icon <png>            # icon sanity check
```

`pack`:

- validates the manifest (id, names, semver, `abiVersion: 2`, entry path, permissions
  — `net`, `shared-storage`, `user-read`, `user-write`, `sd-read`, `audio`, `power`,
  `notify`, `vibrate`, `tasks`, `secrets`, `microphone`);
- finds the ELF in the app dir or `build/` (`build_app.sh` output), rejects non-ELF,
  parses it as RISC-V ELF32 and refuses unresolved non-runtime symbols;
- validates `icon.png` if present (1-bit or gray/palette, 90×90 or 128×128, square);
- writes `size` + `sha256` of the ELF into the packaged manifest.

`install-check` mirrors the device install without unpacking: safe paths (no `..`,
no absolute, no duplicates), manifest rules, size/sha256 match, icon, ELF machine
`RISC-V`, ELF32 little-endian, entry inside executable code, undefined symbols
resolvable from `abi_symbols.txt`. It prints a checklist and exits 1 on any failure.

`new` writes a compilable app (label + button), a manifest, a 128×128 1-bit PNG icon
generated in pure Python, and an `assets/` directory — a package that installs as-is.

Package layout:

```
myapp.mospkg (zip)
  manifest.json     id, name, nameEn, version, abiVersion, entry, permissions,
                    minFirmware, size, sha256, assets
  <entry>.elf       built by sdk/build_app.sh
  icon.png          128x128 (or 90x90) 1-bit/grayscale
  assets/...        optional, read through file_* relative to the app root
```

---

# Design rules for app authors

- Check `abi_version`, `struct_size` and `caps` before using a group; use
  `MOS_HAS_FIELD` for anything appended.
- Widgets and callbacks live on the UI thread; long work goes to `task_spawn`.
- Use `text_measure`/`text_wrap` rather than character estimates; e-ink layout must not
  clip a line.
- Redraw deliberately: e-ink refresh is the expensive part. Coalesce work, avoid timers
  that touch the screen every second; canvases are cheapest when committed once.
- Storage paths are relative to the app root; no `..`, no absolute paths.
  `user/...` reaches the shared user area (`user-read`/`user-write`);
  `sd/...` reaches the whole card read-only (`sd-read`). Save with
  `write` + `rename` so an interrupted save never truncates the old file.
- Own your app's visual identity: standard widgets are optional. Use custom
  canvas drawing or a mixture of widgets and canvases for your own controls,
  artwork and layout. Size content from `api->width/height`; keep system chrome
  outside the app area. See `../docs/APP-EXPERIENCE.md` for the customization
  contract and capabilities that still need validation or SDK work.
- Integration with core apps/community apps uses documented shared user-area
  formats and public host services (reading context, now-playing/audio,
  attachments/deep links), never another app's private data or source. See
  `../docs/ARCHITECTURE.md`; new public ABI fields stay append-only and
  feature-checked.

## Open ABI questions

- ~~`MOS_EVENT_TOUCH` data layout~~ — resolved in 2.1: data is a
  `mos_touch_event_t*` carrying `phase` and `time_ms`; list clicks carry
  `const int32_t*` row indices. The simulator and samples use both.
- `canvas_text` `y` is the top of the text line in the simulator; worth stating in
  the header when the ABI text is next touched.
- `secret_*` returns `bool` only: an app cannot distinguish "wrong permission" from
  "not found". Acceptable for 2.1; a result code would be a 2.2 append.
- The ABI 2.1 commit placed `mos_touch_event_t` above the `mos_touch_phase_t` enum it
  uses, which does not compile; `sdk/include/mos_api.h` has been reordered (enum
  first, no semantic change). Re-check after the next header commit.
