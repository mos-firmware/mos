# Service-owned background audio session (P1-03a)

**P1-04 update:** Voice/WAV playback and the separate `microphone` capture
permission/ABI are now implemented; see `docs/MICROPHONE-WAV.md`. Statements
below that `MOS_AUDIO_SOURCE_VOICE` returns `EUNSUPPORTED` describe the
P1-03a slice only; the session policy, Music/Book arbitration and append-only
shape are unchanged.

**P1-03c update:** the service now owns a bounded per-source audio queue
(Music/Book) and `audio_next`/`audio_prev`/EOF advance are real (P1-03c). See
`docs/AUDIO-QUEUE.md`. The P1-03a statements below that next/prev always return
`EUNSUPPORTED` still hold when no owned queue is set (which is what the retained
P1-03a tests exercise); old/P1-03a hosts without the queue capability keep the
same honest UNSUPPORTED behavior.

## 1. Policy (SHIP-VISION §4.4 / Phase 0.6)

- One active source: Music, Audiobook (`BOOK`), Voice Note playback (`VOICE`
  reserved for P1-04), ringtone/call. The audio service owns the session; app
  UI close/switch does not stop playback (runtime release never touches audio).
- Starting a non-Music source while Music is active remembers Music path,
  title, position, duration and user-pause flag. Another non-Music source keeps
  that remembered Music; starting Music clears it. `audio_restore_music()`
  restores the remembered track at its saved position (decoder seeks there
  after opening), keeps current route/volume and follows remembered user-pause;
  rejected when none remembered, interrupted, or file/SD missing (remembered
  entry retained on missing-file error).
- Voice/WAV playback is **P1-04** and returns explicit
  `MOS_AUDIO_EUNSUPPORTED` / `MOS_ERR_UNSUPPORTED`; the MP3 backend never
  claims to decode WAV.
- Pause/resume/stop/seek act on the active session. Explicit user pause sets
  `USER_PAUSED`; pause during an interruption is remembered and wins over
  interruption-end auto-resume. Validation failures preserve prior state.
- Route (`LOCAL`/`BT`) and volume (0..100) are current user controls preserved
  across replacement/restore and reflected in snapshot and legacy `audio_info`.
  Route changes/new play/resume/restore are busy during an interruption; stop
  and volume still work. Legacy chip mode 3 (`BT_RECEIVE`) stays a raw chip
  route and does not become the session playback route.
- Arbitration bits: `MOS_AUDIO_INTERRUPT_CALL` (1), `_RING` (2), `_RECORD` (4).
  `begin` pauses a playing session without setting user pause, saves route
  (first reason) and blocks new play/resume/route/restore. `end` clears the
  reason; when none remains it restores the saved route and resumes only if
  not user-paused. CALL/RING may overlap; RECORD during CALL/RING is `EBUSY`.
  Duplicate begin/end is idempotent with no revision bump.
  `mos_audio_ring_start/stop()` wrap RING arbitration plus synthesised tone.
  Route restore on interruption end is honest: the service enqueues the route
  request with `resume_after`; RESUMED/decoder resume waits for apply success.
  Queue failure or chip-mode failure marks an ERROR snapshot (no fake PLAYING).
- Next/previous controls were **reserved but disabled** in P1-03a: there was no
  service-owned playlist/queue and no callback/poll dependency on an unloaded
  source app. P1-03c adds the owned bounded queue: with no queue set (or VOICE,
  or an old host) `mos_audio_session_next/prev()` and `audio_next/audio_prev`
  still return `MOS_AUDIO_EUNSUPPORTED` / `MOS_ERR_UNSUPPORTED` with no state or
  counter mutation and `next_request`/`prev_request` stay 0. With a queue they
  perform real bounded transitions (see `docs/AUDIO-QUEUE.md`).

## 2. Observed backend state and generation acknowledgement

`services/audio/mos_audio_backend.{c,h}` is the production adapter seam shared
by firmware and host tests. Its fields track the requested decoder generation,
whether the current generation has been acknowledged by a successful
`mos_mp3_open` + header read, and owned error text.

- Accepted `mos_audio_session_play`/`restore_music` increments `play_gen` and
  calls `mos_audio_backend_begin`. Snapshot state is **STARTING** (source,
  title, path and metadata visible) — never fake PLAYING from the request.
- Decoder success is applied only when `gen == s.play_gen && s.run` and
  `mos_audio_backend_open_ok(backend, seen_gen)` succeeds; only then state
  becomes PLAYING/PAUSED (model state). Duration/position/revision update.
- Missing/corrupt file after open/header failure calls
  `mos_audio_backend_fail(..., text)` and keeps model source/title/path so the
  snapshot is useful **ERROR** with `error[64]` text; prior model metadata is
  not erased by a model stop. Decode error uses the same error snapshot.
  Validation/argument failures before commit leave prior session state intact.
- Stale open/error/EOF/seek/chunk completions are checked against the generation
  captured at loop top and rejected after replacement/stop (no state/log/EOF
  application). EOF calls `mos_audio_backend_eof(seen_gen)` on match only;
  stop clears backend state. Sink fatal I2S open/write retains the accepted
  P1-03 repair (stops ringtone producer, sets ring false, async flush drain,
  emits EIO; never calls `flush_pcm()` from sink) plus model/backend stop.
- Decoder never holds `s.lock` across `mos_mp3_open`, `AT+SAMPLE` commands or
  `flush_pcm()` waits. The pre-existing nested non-recursive lock in the
  success block was removed; locks are balanced around each state read/write.

## 3. Service contract

`os/interfaces/mos_audio_session.h` declares native hooks implemented by
`services/audio/mos_audio.c` (backed by `mos_audio_session_model.{c,h}` and
`mos_audio_backend.{c,h}` under the service mutex):

```c
int mos_audio_session_play(mos_audio_source_t source, const char* path, const char* title);
int mos_audio_session_pause(void);
int mos_audio_session_resume(void);
int mos_audio_session_stop(void);
int mos_audio_session_seek(uint32_t position_ms);
int mos_audio_session_restore_music(void);
int mos_audio_session_interrupt(uint32_t reason, bool begin);
int mos_audio_session_next(void);   /* owned queue: OK/BUSY/INVALID; UNSUPPORTED with no queue */
int mos_audio_session_prev(void);   /* owned queue: OK/BUSY/INVALID; UNSUPPORTED with no queue */
int mos_audio_session_queue_set(mos_audio_source_t source, const mos_audio_queue_t* queue,
                                uint32_t flags);
int mos_audio_session_queue_start(mos_audio_source_t source, uint32_t index);
mos_result_t mos_audio_session_queue_info(mos_audio_queue_info_t* out, uint32_t out_size);
bool mos_audio_session_queue_ready(void);
mos_result_t mos_audio_session_get(mos_audio_session_t* out, uint32_t out_size);
bool mos_audio_session_ready(void);
```

Paths follow `mos_audio_play_file()` rules; title NULL/"" derives basename;
VOICE returns `MOS_AUDIO_EUNSUPPORTED`. Existing `mos_audio_pause/resume/stop/
seek/play_file/status` remain compatible and delegate to session transitions;
legacy `audio_play` records source MUSIC with basename title.

## 4. Public app ABI (append-only)

Five fields are appended at the END of `struct mos_api` after `intent_finish`
(`sdk/include/mos_api.h`); all pre-intent offsets are unchanged. Capability
`MOS_CAP_AUDIO_SESSION = 1ull << 16` is advertised with `MOS_CAP_AUDIO` for
manifest `"audio"`. Wrappers are in `mos_abi.c`; `sdk/abi_symbols.txt` and
`sdk/README.md` mirror this contract.

- `audio_play_session(host, path, title, source, flags)`: path rules as
  `audio_play`; flags only `MOS_AUDIO_LOOP`; success updates legacy bounded
  `audio_info.track`. Voice/WAV -> `MOS_ERR_UNSUPPORTED`. Error map as legacy
  audio group (`BUSY`, `INVALID`, `IO`, `UNSUPPORTED`, `DENIED`).
- `audio_session_info(host, out, out_size)`: owned `mos_audio_session_t`
  (version 1): source, observed state (`IDLE/PLAYING/PAUSED/STARTING/ERROR`),
  route (`LOCAL/BT`), volume, position/duration, interruptions, monotonic
  revision, next/prev accepted-queue counters (0 while no queue is set),
  flags (`USER_PAUSED`, `MUSIC_REMEMBERED`, `INTERRUPTED`, `ENDED`),
  `title[128]`, `path[512]`, `error[64]`. Caller zeroes, sets `struct_size`/`version`, passes
  `out_size=sizeof(out)`. NULL/short/size mismatch -> `MOS_ERR_INVALID`; wrong
  version -> `MOS_ERR_UNSUPPORTED`; output untouched on error. `MOS_OK`
  source NONE/state IDLE is idle; ERROR retains metadata/error text.
- `audio_restore_music(host)`: odd/restore hooks with same mapping; starts
  observed STARTING; `INVALID` none, `BUSY` interrupted, IO missing file.
- `audio_next(host)` / `audio_prev(host)`: explicit owned-queue transitions
  when a queue exists (OK/BUSY/INVALID with accepted counters); with no queue,
  VOICE, or an old host they keep `MOS_ERR_UNSUPPORTED` with no state/counter
  mutation.
- `audio_queue_set` / `audio_queue_start` / `audio_queue_info` and
  `MOS_CAP_AUDIO_QUEUE` are the P1-03c append (END of the table); see
  `docs/AUDIO-QUEUE.md`.
- Old hosts: apps check `MOS_HAS_FIELD`, both caps and non-NULL; old apps keep
  existing eight-field audio group unchanged.

## 5. Tests, mocks, simulator, sample

- `services/audio/host_test/run.sh` retains parser/MP3 test and appends:
  1. seeded `test_session_model.c` with 48 assertions (ASan/UBSan);
  2. `test_audio_backend.c` compiling real `mos_audio_backend.c` +
     `mos_audio_mp3.c` + minimp3 + fixtures: valid MP3 leaves STARTING until
     open/header ack; missing and corrupt file surface ERROR text; wrong/stale
     generations (open/error/EOF) after replace/stop rejected; EOF only current;
  3. `test_queue_model.c` (P1-03c): owned queue bounds/copy, next/prev/EOF,
     remembered Music queue/index, interruption busy and VOICE single-source.
- **Production session acceptance diagnostic**: `MOS_AUDIO_SESSION_AUTOTEST`
  (CMake option, default `OFF`) starts `session_autotest_task` in the real
  service. It drives real `mos_audio_session_play/get/stop/restore/interrupt`
  and the real decoder/MP3 path with a test-only decoder-open gate and sink
  held off (no I2S/chip-clock reliance), logging decoder high-water mark
  (`dec_hwm`). It is read-only over an isolated SD directory and requires the
  explicit marker; it never creates, writes or deletes SD files and skips when
  the marker is absent. It asserts deterministic STARTING before ack, eventual
  observed PLAYING with real fixture duration, call pause/resume arbitration,
  Book-replaces-Music + restore_music, corrupt file ERROR metadata/text,
  stale-open suppression after rapid replacement/stop, missing-file ENOENT
  preserving prior state, and Voice/next/prev UNSUPPORTED.
- `os/components/runtime/host_test/run.sh` retains frozen legacy tests/mocks;
  companion `test_audio_session_extra.inc` exercises permissions/caps, snapshot
  validation/untouched errors, observed STARTING/PLAYING/ERROR metadata/text,
  Music->Book remembered position, seek/volume/route, UNSUPPORTED next/prev
  with no mutation, user pause during call winning over call end, ring
  auto-resume, restore at saved position/current route+volume, stop
  preservation, legacy `audio_info` mirroring, scripted error mapping,
  Voice/WAV UNSUPPORTED and old-table fallback. Mock
  `mos_audio_mock.{h,c}` is model-backed with decoder ack/fail helpers.
- `sim/sim_api.c` implements legacy audio + session parity: observed
  STARTING on first snapshot after valid play/restore then deterministic
  PLAYING; path containing `.bad`/`bad.mp3` completes as ERROR; Voice and
  next/prev return UNSUPPORTED with no mutation; no decoder timing (position
  changes via seek only; duration 0). `sdk/samples/audio_session/audio_session.c`
  with `sim/scripts/audio_session.script` is the executable sample/fallback
  flow (`sim/run.sh audio_session`).
- `sdk/host/mock_host.h` and `sdk/host/mos_host.c` implement matching
  deterministic audio/session behavior (STARTING/ack/fail helpers in
  mock_host, call-logging harness in mos_host).

## 6. Exact commands (maintainer to run on Linux)

```sh
# audio unit/seam tests (parser/MP3, seeded model 48, backend seam)
bash services/audio/host_test/run.sh

# runtime host suite (frozen legacy + companion session assertions)
bash os/components/runtime/host_test/run.sh

# simulator executable sample
sim/run.sh audio_session

# firmware build + emulator diagnostic/release boot as required by phase gate
cd os && . ~/esp-idf/export.sh && idf.py -B build/<name> -DIDF_TARGET=esp32s31 build
MOS_EMU_BOARD_DIR=$(mktemp -d) tools/emu/run.sh --build-dir <name> --timeout 50
```

### Production session acceptance run (isolated emulated SD, diagnostic only)

```sh
# Run on Linux, in an isolated checkout, with the ESP-IDF environment loaded.
cd os
idf.py -B build/session-at -DIDF_TARGET=esp32s31 -DMOS_MINIMAL=OFF \
  -DMOS_AUDIO_SELFTEST=OFF -DMOS_READER_FLASHCARDS_AUTOTEST=OFF \
  -DMOS_AUDIO_SESSION_AUTOTEST=ON reconfigure
cmake --build build/session-at --parallel 16
cd ..
fixture_root=$(mktemp -d /tmp/mos-audio-session.XXXXXX)
mkdir -p "$fixture_root/tree/audio_session_autotest" "$fixture_root/board"
cp services/audio/host_test/fixtures/tone16k.mp3 \
  "$fixture_root/tree/audio_session_autotest/fixture.mp3"
printf 'invalid mp3\n' > "$fixture_root/tree/audio_session_autotest/corrupt.mp3"
printf 'isolated fixture\n' > "$fixture_root/tree/audio_session_autotest/ALLOW"
python3 tools/emu/mkfat_tree.py --size-mb 64 \
  "$fixture_root/tree" "$fixture_root/board/sd.img"
MOS_EMU_BOARD_DIR="$fixture_root/board" bash tools/emu/run.sh \
  --build-dir session-at --control-port none --timeout 60 \
  --expect "mos.audio.session_autotest: PASS"
```

The task logs `SKIP marker/sd unavailable ...` (never PASS) when the marker or
SD is absent. Expected PASS marker is the exact log substring
`mos.audio.session_autotest: PASS checks=<n> dec_hwm=<hwm> fixture=... corrupt=...`.
`MOS_AUDIO_SESSION_AUTOTEST` is OFF in release/full images; the task is
read-only (no SD writes/deletes), never touches existing user files, and does
not require I2S consumption or a chip clock (sink held off during the test).
Fatal sink I2S open/write failures preserve ringtone stop + async sink-owned
drain (never `flush_pcm()` from sink) and now expose observed ERROR with
useful metadata/text for the active track; route-restore queue/chip failure
likewise stops run/playing and stays ERROR.

## 7. Not confirmed on a device

Speaker and Bluetooth route changes, playback that continues while switching apps, pausing for a real call, and
route restore afterwards. The minimp3 decoder needs a 16,608-byte stack frame, so its task has a 24 KiB stack in
PSRAM; do not shrink it.
