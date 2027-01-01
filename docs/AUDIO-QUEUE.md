# Service-owned audio queue, next/previous and EOF completion (P1-03c)

_The audio service owns a bounded queue of copied path/title entries per playback source. Next and Previous
are real bounded transitions, and the end of a file advances without any app callback or poll._

## 1. Public contract (append-only)

Three fields are appended at the END of `struct mos_api` after
`audio_mic_stop`; every existing field/offset is unchanged:

```c
#define MOS_AUDIO_QUEUE_VERSION 1u
#define MOS_AUDIO_QUEUE_MAX_ENTRIES 16
#define MOS_AUDIO_QUEUE_PATH_MAX MOS_AUDIO_SESSION_PATH_MAX    /* 511 content bytes */
#define MOS_AUDIO_QUEUE_TITLE_MAX MOS_AUDIO_SESSION_TITLE_MAX  /* 127 content bytes */

typedef struct {
    uint32_t struct_size;  /* input: sizeof(mos_audio_queue_t) */
    uint32_t version;      /* input: MOS_AUDIO_QUEUE_VERSION */
    uint32_t count;        /* 0..16; 0 clears the source's queue */
    uint32_t start_index;  /* input: 0..count-1 when count > 0; ignored when 0 */
    uint32_t flags;        /* reserved, must be 0 */
    char paths[MOS_AUDIO_QUEUE_MAX_ENTRIES][MOS_AUDIO_QUEUE_PATH_MAX + 1];
    char titles[MOS_AUDIO_QUEUE_MAX_ENTRIES][MOS_AUDIO_QUEUE_TITLE_MAX + 1];
} mos_audio_queue_t;

typedef struct {
    uint32_t struct_size;  /* input: sizeof(mos_audio_queue_info_t) */
    uint32_t version;      /* input: MOS_AUDIO_QUEUE_VERSION */
    uint32_t source;       /* active source, or NONE when idle */
    uint32_t count;        /* entries in the active source's queue */
    uint32_t index;        /* current entry; 0 when count == 0 */
    uint32_t flags;        /* reserved, always 0 */
} mos_audio_queue_info_t;

int32_t (*audio_queue_set)(void* host, const mos_audio_queue_t* queue,
                           uint32_t queue_size, uint32_t source, uint32_t flags);
int32_t (*audio_queue_start)(void* host, uint32_t source, uint32_t index);
mos_result_t (*audio_queue_info)(void* host, mos_audio_queue_info_t* out,
                                 uint32_t out_size);
```

Capability: `MOS_CAP_AUDIO_QUEUE = 1ull << 19`, appended after
`MOS_CAP_MICROPHONE` (18) and advertised only with the manifest `audio`
permission AND a service that reports `mos_audio_session_queue_ready()`.
Queue calls require `"audio"` plus `MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION |
MOS_CAP_AUDIO_QUEUE` and non-NULL fields (`MOS_HAS_FIELD` for old tables).

### Bounds and ownership

- At most 16 entries per source; each path at most 511 bytes and title 127 bytes
  including the NUL. Empty title derives the path basename. Empty paths,
  out-of-range count/start_index, non-zero flags or unknown source are
  `MOS_ERR_INVALID`.
- Paths use the existing `audio_play` rules: app-relative, `"user/..."` with
  user-read, read-only `"shared/..."`. The runtime resolves and contains every
  entry with `audio_path()` at set time; the service copies every entry. No app
  pointer, callback or poll survives the call. Caller storage may be reused
  immediately after the call.
- Both source queues (Music and Book) live in audio-service memory and survive
  app unload/rebind. They are in-memory only: restarting the device loses them.
- VOICE is single-source: its queue is always empty; queue set/start return
  `MOS_ERR_UNSUPPORTED` and next/prev stay `MOS_ERR_UNSUPPORTED`.

### Validation and errors

- `audio_queue_set`: NULL/short buffer, wrong `struct_size`/`queue_size`,
  unknown version, count > 16, `start_index >= count`, flags != 0, empty path,
  path/title too long, or unknown source -> `MOS_ERR_INVALID` (version ->
  `MOS_ERR_UNSUPPORTED`; VOICE -> `MOS_ERR_UNSUPPORTED`). All entries are
  validated before the queue is replaced, so no partial queue is visible.
  Interruption (CALL/RING/RECORD) -> `MOS_ERR_BUSY`. The runtime resolves each
  entry into a temporary heap copy; allocation failure -> `MOS_ERR_NOMEM`.
- `audio_queue_start`: no queue / index out of range -> `MOS_ERR_INVALID`;
  VOICE / absent queue cap -> `MOS_ERR_UNSUPPORTED`; interruption ->
  `MOS_ERR_BUSY`; accepted -> `OK` with observed `STARTING` then
  `PLAYING`/`ERROR`.
- `audio_queue_info`: NULL/short/size mismatch -> `MOS_ERR_INVALID`; wrong
  version -> `MOS_ERR_UNSUPPORTED`; output untouched on error; permission/cap
  missing -> `MOS_ERR_DENIED`.
- Missing/unopenable queue entry: accepted, then observed `ERROR` with the
  entry's source/title/path and bounded `error[]` text. It never fakes
  `PLAYING`, is never silently skipped, and the queue index stays on the failed
  entry. An explicit `audio_next`/`audio_prev` may then move past it.
- Old/short tables: old apps keep their offsets; old hosts advertise no queue
  cap, deny queue calls, and keep `audio_next`/`audio_prev` honestly
  `UNSUPPORTED` with no state/counter mutation.

## 2. Queue policy

- **Set does not play.** `audio_queue_set` replaces/clears the owned queue for
  Music or Book and records `start_index` as the current index (0 for clear). It
  never starts or stops the active track. To play a queue: set it, then call
  `audio_queue_start(source, index)`.
- **Direct play replaces the queue.** `audio_play_session`/legacy `audio_play`
  of a source clears that source's queue. Starting Music clears remembered
  Music; starting Book remembers the active Music track (position copied after
  live sync) while leaving the owned Music queue/index intact.
- **Next/Previous.** `audio_next`/`audio_prev` operate on the active source's
  owned queue. Result order:
  1. no queue for the active source (including idle source NONE and VOICE) ->
     `UNSUPPORTED`, no state/counter/revision change (preserves P1-03a
     behavior);
  2. interruption active -> `BUSY`, no change;
  3. first/last boundary -> `INVALID`, no change;
  4. otherwise `OK`: the adjacent copied entry becomes the active source and is
     observed `STARTING`, and `next_request`/`prev_request` increments.
  Explicit transitions are allowed from `ERROR`/`STARTING` so a failed entry can
  be left without corrupting the queue.
- **EOF.** The decoder task advances to the next owned entry under the service
  lock with no app callback and no polling; the new generation is observed
  `STARTING` and a missing/corrupt entry surfaces `ERROR` through the normal
  open-failure path. EOF does not increment the next/prev counters. The
  last-entry EOF uses the existing end-of-session handling (state `IDLE`,
  `ENDED` flag). An explicit loop (`audio_play_session` with `MOS_AUDIO_LOOP`
  at the decoder seam) still loops before EOF.
- **Stop / replace / stale completions.** Stop clears the active source and
  decoder generation but keeps the owned queues; direct play/replace clears the
  replaced source's queue; queue replacement only swaps entries/index. The
  backend generation check still rejects stale open/error/EOF/seek/chunk
  completions after replacement/stop (P1-03a behavior).
- **Remembered Music.** Music queue entries, current index, title/path and
  position survive a Book replacement; `audio_restore_music()` restores the
  remembered Music track at its saved position/index under the existing
  interruption/user-pause/route policy. Starting Music again or another direct
  play follows the rules above.
- **Interruptions, user pause, route/volume.** Existing CALL/RING/RECORD
  arbitration is unchanged: queue set/start/next/prev are busy during any
  interruption, explicit user pause still wins over interruption-end auto
  resume, and route/volume remain current user controls preserved across
  replacement/restore.

## 3. Native service contract

`os/interfaces/mos_audio_session.h` adds:

```c
int mos_audio_session_queue_set(mos_audio_source_t source, const mos_audio_queue_t* queue,
                                uint32_t flags);
int mos_audio_session_queue_start(mos_audio_source_t source, uint32_t index);
mos_result_t mos_audio_session_queue_info(mos_audio_queue_info_t* out, uint32_t out_size);
bool mos_audio_session_queue_ready(void);
```

`mos_audio_session_next/prev()` now call the pure model transitions. The pure
model (`mos_audio_session_model.{c,h}`) owns the bounded queues, current index,
next/prev counters, EOF advance and remembered-Music queue contents; the
hardware/decoder adapter copies the active entry to the decoder generation and
keeps observed STARTING/ERROR/generation semantics. The seeded P1-03a model
tests (48 checks) are unchanged; `test_queue_model.c` adds 72 queue checks.

## 4. Shell now-playing consumer

`os/components/shell/shell_shade.c` adds Prev/Next controls to the NOW PLAYING
card (two 56 px targets under the existing transport row). Support is detected
from the weak native symbols `mos_audio_session_queue_info` +
`mos_audio_session_next` + `mos_audio_session_prev` and a successful owned
queue snapshot; an old/P1-03a image or a failing snapshot keeps the caption
`Next/Previous unsupported (no queue)` and hides both buttons. On a queue-capable
host the buttons are visible but disabled for an empty/one-entry queue or at a
boundary, and enable only for the active source with an adjacent entry while not
busy. Clicking calls the real service `mos_audio_session_prev/next`; the
observed `STARTING` entry is shown. An empty active queue shows `No queued
tracks`. No shell queue state is stored and no unloaded app is polled. The P1-03b
controls, states, seek/volume/route paths and its SE-002 poll/interruption
semantics are preserved.

Preview harness (`os/components/shell/preview/harness/host_stubs.{c,h}`,
`now_playing_tests.inc`) supplies a fake queue snapshot (support on/off, count,
index), dispatch counters and old-host simulation; the retained P1-03b checks
are unchanged and 12 queue checks are appended.

## 5. Host/mock/simulator parity

- `os/components/runtime/host_test/mos_audio_mock.{c,h}` uses the shared pure
  model: queue set/start/info, next/prev, EOF helper
  (`mos_audio_mock_eof`), `queue_ready` old-host switch, and
  next/prev/start/set counters for tests.
- `sdk/host/mos_host.c` (logger harness) and `sdk/host/mock_host.h` implement the
  same owned queues, remembered-Music/ERROR rules, next/prev boundaries, call
  busy checks, and the deterministic EOF convention below.
- `sim/sim_api.c` implements the same ABI-level queue behavior and advertises
  `MOS_CAP_AUDIO_QUEUE`. The simulator has no decoder timing, so it uses a
  documented deterministic EOF convention: `audio_seek_ms(host, UINT32_MAX)`
  completes the current entry (next owned entry -> observed `STARTING`; last
  entry -> `IDLE`/`ENDED`; loop restarts at 0). This is only a simulator/logger
  test convention; the real service advances on the decoder's actual EOF.
  A queue entry whose path contains `.bad`/`bad.mp3` opens as observed `ERROR`.
- `sdk/samples/audio_session/audio_session.c` now feature-checks the queue
  fields/caps and old-table/short-struct/missing-cap fallbacks, validates queue
  info/set errors, plays a 3-entry queue, exercises next/prev/counters, EOF
  advance/ENDED, remembered Music queue/index across Book + restore, VOICE
  single-source, a missing `.bad` entry observed as ERROR without skipping, and
  clearing the queue. `sim/scripts/audio_session.script` renders the flow.

## 6. Tests

```sh
bash services/audio/host_test/run.sh
bash os/components/runtime/host_test/run.sh
sim/run.sh audio_session
```

Not confirmed on a device: real speaker and Bluetooth output, calls during a queued track, and recovery when a
queued file is removed from the card.
