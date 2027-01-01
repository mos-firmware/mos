# Microphone capture + WAV/raw playback (P1-04)

_Capture is 16 kHz mono signed 16-bit PCM WAV, for Voice Notes. Playback uses the audio session (source
`VOICE`). Raw PCM without a header is not supported. Real microphone and speaker use is not confirmed._

## 1. Permission, capability and gating

- New manifest permission `"microphone"` (`MOS_PERM_MICROPHONE = 1u << 11`),
  **separate** from `"audio"`. Validated by `os/components/runtime/mos_manifest.c`
  and `tools/mospkg/mospkg.py` (manifest/package docs).
- New capability `MOS_CAP_MICROPHONE = 1ull << 18` at the END of the capability
  enum. The runtime advertises it only when the bound app's manifest grants
  `"microphone"` **and** `mos_audio_capture_ready()` is true (the audio service
  capture worker is initialized). A missing service therefore advertises no cap
  and denies capture honestly.
- Capture calls (`audio_mic_start/info/pause/stop`) require the manifest
  permission, the advertised cap and a non-NULL field; otherwise
  `MOS_ERR_DENIED` with log `operation=microphone stage=permission result=denied`.
  The audio service is never reached.
- WAV/Voice playback uses the existing audio/session gating: manifest
  `"audio"` plus `MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION`; it does **not**
  require `"microphone"`.
- Capture also requires `"user-write"` and a destination in the public user
  area (`user/...`). The runtime resolves the path with the normal contained
  user-area resolver (rejects `.`/`..`, empty segments, absolute paths,
  backslashes, over-long paths, bare `user`) and passes the absolute SD path to
  the service. Without `"user-write"` the wrapper returns `MOS_ERR_DENIED`.
  Paths outside `user/` (app-private, `shared/`, `sd/`) are invalid for
  capture.
- The runtime creates the destination's parent folder inside `user/` (for
  example `user/voicenotes`) before calling the service, matching the
  "first writer creates its subfolder" rule; actual file creation/finalize
  failures still surface from the service as `MOS_ERR_IO`.
- Existing apps/hosts are unaffected: old shorter `struct mos_api` tables do
  not expose the appended fields; all audio fields remain append-only.

## 2. Public ABI (appended at the END of `struct mos_api` after `local_time_snapshot`)

```c
int32_t (*audio_mic_start)(void* host, const char* path, uint32_t flags);
mos_result_t (*audio_mic_info)(void* host, mos_microphone_info_t* out, uint32_t out_size);
int32_t (*audio_mic_pause)(void* host, bool paused);
mos_result_t (*audio_mic_stop)(void* host);
```

```c
#define MOS_MICROPHONE_INFO_VERSION 1u
#define MOS_MICROPHONE_PATH_MAX 511
#define MOS_MICROPHONE_ERROR_MAX 63
#define MOS_MICROPHONE_MAX_MS 1800000u /* 30 minutes */

typedef enum {
    MOS_MICROPHONE_IDLE = 0,
    MOS_MICROPHONE_RECORDING = 1,
    MOS_MICROPHONE_PAUSED = 2,
    MOS_MICROPHONE_FINISHED = 3,  /* finalized valid WAV at path[] */
    MOS_MICROPHONE_ERROR = 4,     /* stopped/failed; see error[] */
} mos_microphone_state_t;

enum { MOS_MICROPHONE_FLAG_MUTED = 1u << 0 }; /* call mute active: silence recorded */

typedef struct {
    uint32_t struct_size;   /* input: sizeof(mos_microphone_info_t) */
    uint32_t version;       /* input: MOS_MICROPHONE_INFO_VERSION */
    uint32_t state;         /* mos_microphone_state_t */
    uint32_t flags;         /* MOS_MICROPHONE_FLAG_* */
    uint32_t elapsed_ms;    /* recorded PCM duration, 0..max_ms */
    uint32_t max_ms;        /* MOS_MICROPHONE_MAX_MS */
    uint32_t level;         /* peak amplitude of the last block, 0..32768 */
    char path[MOS_MICROPHONE_PATH_MAX + 1];  /* public user path */
    char error[MOS_MICROPHONE_ERROR_MAX + 1]; /* owned text when ERROR */
} mos_microphone_info_t;
```

Validation mirrors the audio session snapshot: caller zeroes, sets
`struct_size = sizeof(out)` and `version`, passes `out_size = sizeof(out)`.
`NULL`/short/`struct_size`/`out_size` mismatch -> `MOS_ERR_INVALID`; wrong
version -> `MOS_ERR_UNSUPPORTED`; output untouched on error. Forward a
`mos_result_t` for `audio_mic_info`/`audio_mic_stop`; `audio_mic_start` and
`audio_mic_pause` return the integer `MOS_ERR_*`/`MOS_OK` codes.

Error mapping used by the wrappers (service `MOS_AUDIO_*` -> app):

| condition | app result |
|---|---|
| no permission / cap / user-write | `MOS_ERR_DENIED` |
| NULL/empty path, flags != 0, bad user path | `MOS_ERR_INVALID` |
| capture active, CALL/RING owns the mic, or service busy | `MOS_ERR_BUSY` |
| no SD (`ENOENT`), destination/temp exists, storage error | `MOS_ERR_IO` |
| service not initialized / capture ready false | `MOS_ERR_UNSUPPORTED` (and no cap) |

`audio_mic_start` flags must be 0. `audio_mic_pause` while idle is
`MOS_ERR_INVALID`. `audio_mic_stop` is idempotent and returns `MOS_OK` when
nothing is recording; a failed finalize returns `MOS_ERR_IO`.

## 3. Service contract and ownership

`os/interfaces/mos_audio_microphone.h` declares the native hooks implemented
by `services/audio/mos_audio.c`:

```c
bool mos_audio_capture_ready(void);
int  mos_audio_capture_start(const char* path, const char* owner, uint32_t flags);
int  mos_audio_capture_pause(bool paused);
mos_result_t mos_audio_capture_info(mos_microphone_info_t* out, uint32_t out_size);
int  mos_audio_capture_stop(void);
void mos_audio_capture_on_app_release(const char* app_id);
void mos_audio_capture_on_suspend(void);
```

**The service owns the WAV file**; the app does not write it. Capture uses a
dedicated worker task (`mos_audio_mic`, stack in PSRAM) that reads 40 ms blocks
(640 samples) from the chip's 16 kHz I2S RX. `services/audio/mos_audio_wavrec.c`
(real production writer, host-tested) writes:

- Canonical RIFF/WAVE, PCM format tag 1, mono, 16,000 Hz, signed 16-bit LE,
  block align 2, byte rate 32,000; `fmt ` + `data` chunks; 44-byte header.
- Transactionally: header/PCM go to the sibling `.<name>.part` temp file
  (same folder); finish patches RIFF/data sizes, flushes, closes, and renames
  to the requested name. It never truncates or overwrites an existing
  destination (existing destination or temp is rejected at start; a failed
  finalize leaves only an ignored `.part`).
- Bounded at 30 minutes (`MOS_MICROPHONE_MAX_MS` = 1,800,000 ms = 57,600,000
  PCM bytes + header). When full, the recording auto-finalizes.
- `elapsed_ms` is derived from PCM bytes actually written (`bytes / 32`), so
  silence/stalls never fabricate duration. `level` is the peak of the last
  accepted block.

A start failure before acceptance (bad path/flags, no SD, destination/temp
exists, storage open failure) returns a code and does not disturb a prior
FINISHED/ERROR snapshot. An accepted capture is refused `MOS_AUDIO_EBUSY` while
another capture is active or while CALL/RING owns the mic.

### Ownership, arbitration and cleanup

- Starting capture applies the P1-03a `RECORD` interruption: an active
  Music/Book/Voice playback session is paused (without setting the user-pause
  flag) and playback/route/restore are blocked while recording. Existing
  remembered-Music and user-pause semantics are unchanged.
- Calling/ringing wins over the microphone: capture start is refused BUSY
  while CALL/RING owns the mic (and `RECORD` cannot begin over CALL/RING).
  Beginning a CALL or RING while a capture is active requests that the worker
  finalize the WAV and clear `RECORD`; because CALL/RING remains set, playback
  does not resume until the interruption ends. No call audio is captured.
- The existing in-call mute is honored: while `mos_audio_call_mute(true)` is
  active the worker writes silence and the snapshot reports
  `MOS_MICROPHONE_FLAG_MUTED`/level 0; it never bypasses mute.
- Recording is foreground-only and never survives app exit:
  - `mos_abi_release_app()` calls `mos_audio_capture_on_app_release(s_app_id)`
    before clearing the app id; it stops/finalizes only a capture whose owner
    matches that app. Playback sessions are not stopped by app release.
  - `mos_runtime_suspend()` (system sleep) calls
    `mos_audio_capture_on_suspend()`, which stops any active capture. Shell
    hide/close goes through `mos_app_close()` -> release -> the same hook.
  - Explicit stop, the 30-minute cap, and call/ring beginning finalize too.
- Stop/finalize is bounded: stop and lifecycle hooks wait up to 3 s for the
  worker, which finishes at most one 40 ms block/250 ms read. The worker then
  closes the 16 kHz bus and ends `RECORD`; a playing session resumes only if
  it was not user-paused and no other interruption remains. `audio_mic_stop`
  is idempotent.
- Physical mute/call/ring paths that are not present on Wi-Fi-only or
  non-cellular builds simply never raise those interruptions; the hook and
  policy are tested through the service session/mocks.

## 4. WAV/Voice playback

Voice playback uses the accepted session/gating with no new playback fields:

```c
api->audio_play_session(host, "user/voicenotes/note.wav", "Note",
                        MOS_AUDIO_SOURCE_VOICE, flags);
```

- Only the canonical 16 kHz mono 16-bit PCM WAV above is accepted by the
  production `services/audio/mos_audio_wav.c` reader (host-tested). It parses
  RIFF/WAVE chunks with strict format validation, streams PCM from the data
  chunk, supports duration/position, byte seek, output rate 16000 and EOF.
  Trailing/odd chunks are skipped safely; extra non-audio chunks such as `LIST`
  are tolerated; a data chunk longer than the file is clamped to the available
  bytes.
- Malformed/unsupported WAV (not RIFF/WAVE, missing `fmt `/`data`, wrong
  format/channels/rate/bits, unreadable file) is rejected at decoder open and
  surfaces the observed session ERROR state with bounded `error[]` text such as
  `cannot open WAV`, `bad WAV header`, or `unsupported WAV format`. It never
  reports fake PLAYING.
- Queue/next-prev from P1-03c remain unsupported; `audio_next/audio_prev`
  still return `MOS_ERR_UNSUPPORTED` with no mutation. Voice Note replacement
  remembers Music per the existing audio policy. Loop/seek/pause/resume/stop
  use the same session transitions as MP3; the Music-rate path is not applied
  to WAV (always 16 kHz).
- **Raw** headerless PCM playback is not implemented in v1; no ABI claims it.

## 5. Host mocks, simulator and sample parity

- `sdk/host/mock_host.h` and `sdk/host/mos_host.c`: deterministic microphone
  state (`IDLE/RECORDING/PAUSED/FINISHED/ERROR`), a 40 ms-per-snapshot WAV byte
  clock, deterministic level, and Voice playback accepting `.wav` (malformed
  names or `.bad` -> ERROR). Scripted capture path conventions: a path
  containing `nosd` or `full` fails IO, `denied` returns `MOS_ERR_DENIED`,
  `busy` returns `MOS_ERR_BUSY`, and `.err` starts then becomes ERROR
  (`storage write failed`) after two snapshots. `mos_host.c` also includes the
  new cap and logs every capture call.
- `sim/sim_api.c`: the same deterministic behavior (caps include
  `MOS_CAP_MICROPHONE`, Voice WAV playback, capture state machine and error
  conventions) plus a `samples/microphone` flow.
- `sdk/samples/microphone/microphone.c` + `sim/scripts/microphone.script`
  exercise the fields end to end: old-table/cap checks, snapshot validation,
  invalid/busy paths, start/progress/pause/stop (idempotent), Voice WAV
  `STARTING`->`PLAYING`, and malformed WAV -> `ERROR`. The existing
  `samples/audio_session` was updated from the pre-P1-04 "Voice UNSUPPORTED"
  check to the new WAV `STARTING`->`PLAYING` contract.
- Runtime host mock `os/components/runtime/host_test/mos_audio_mock.{h,c}`
  implements capture with `capture_ready`, scripted start/pause/stop results,
  ownership and release/suspend counters; the runtime companion
  `test_microphone_extra.inc` covers permission/capability separation,
  user-write/path rules, missing service, old/short tables, every error
  mapping, snapshot validation/untouched output, start/pause/stop, RECORD
  arbitration with a playing session, call/ring BUSY, app-release owner match,
  suspend stop, and the explicit service errors.

## 6. Exact public messages / formats

- WAV error texts are bounded in `error[64]`: `cannot open WAV`,
  `bad WAV header`, `unsupported WAV format`, `cannot seek WAV`,
  `WAV seek failed`, `WAV read failed`.
- Capture worker error text (`error[64]`, state ERROR): `microphone
  unavailable`, `microphone read failed`, `storage write failed`,
  `cannot finalize WAV`, `cannot close WAV`, `cannot publish WAV`, `cannot
  create recording file`, `cannot write WAV header`, `no memory for
  recording`, `destination exists`, `partial recording exists`, `path too
  long`, `invalid recording path`. These are for logs/diagnostics; apps should
  branch on the returned codes and the `ERROR` state.
- Voice Note filename convention/path rules remain those of
  `docs/USER-AREA-CONTRACT.md` §5 (`user/voicenotes/YYYYMMDD-HHMMSS.wav`, max
  30 min, optional same-stem `.json`). P1-04 provides the permission/ABI,
  capture-to-WAV, playback and cleanup; Voice Notes app UI/sidecars are P2-09.

## 7. Checks

```sh
# audio host suite: parser/MP3, 48 seeded session-model checks, backend seam,
# and the new production WAV writer+decoder test (ASan/UBSan)
bash services/audio/host_test/run.sh

# runtime host suite (frozen legacy + session/time companions + microphone)
bash os/components/runtime/host_test/run.sh

# sample logger consumer and simulator executable sample
cc -I sdk/include sdk/host/mos_host.c sdk/samples/microphone/microphone.c -o /tmp/mic_host && /tmp/mic_host
sim/run.sh microphone
```

## 8. Not confirmed on a device

The capture task in `mos_audio.c` only runs in the firmware and has no PC test. Check on a device: level and
elapsed time, playback of the recording, mute, a call during recording, a full or removed SD card, and the
30-minute limit.
