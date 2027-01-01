# Now-playing in the shell control centre (P1-03b)

_2026-12-17. Shell UI slice of P1-03. The service, snapshot contract and
call/ring/record arbitration are P1-03a (`docs/AUDIO-SESSIONS.md`); the queue and
real next/previous are P1-03c. The shell is portrait-only (684x1216); 800x524 is
an app launch surface and not a shell surface._

## Surface

The control centre (`shell_shade.c`, `MOS_SHELL_SHADE_CONTROLS`) shows a
**NOW PLAYING** card above the existing frontlight and audio route/volume
controls. It reads the service-owned snapshot through
`mos_audio_session_get(&snap, sizeof(snap))`; it keeps no UI-owned playback
state and has no Home widget.

- Source line: `Music`, `Audiobook`, `Voice note` (reserved), `No source`, or
  `Audio` when the snapshot is unavailable.
- State line: the observed service state — `Idle`, `Starting...`, `Playing`,
  `Paused`, `Error` — with `(busy)` appended while an interruption is active.
- Title line: the snapshot title, ellipsized at a UTF-8 codepoint boundary with
  U+2026. The card also sets LVGL `DOTS` as a final guard.
- Time line: `position / duration`; position is floored to a 10 s bucket and a
  duration of 0 (unknown) prints `--:--`.
- Detail line: the service `error[]` text in ERROR, a failed-action message, or
  `Playback interrupted` / `Finished` where applicable.
- P1-03c adds real Next/Previous controls only when the running host exposes
  the owned-queue hooks (`mos_audio_session_queue_info`, `next`, `prev`) and a
  queue snapshot succeeds. They are hidden with an honest caption on old/P1-03a
  hosts; on a queue-capable host they are visible but disabled when the active
  source has no/one entry or at a boundary. See `docs/AUDIO-QUEUE.md`.

## Controls

| Control | Enabled when | Native call |
|---|---|---|
| Play / Pause | PLAYING with a pause hook, or PAUSED with a resume hook, and not busy | `mos_audio_session_pause()` / `mos_audio_session_resume()` |
| Stop | state is not IDLE (including ERROR and busy, as the service allows) | `mos_audio_session_stop()` |
| Back 30s / Fwd 30s | PLAYING or PAUSED, not busy, seek hook present | `mos_audio_session_seek(target)` |
| Prev / Next | queue snapshot succeeds, active source matches, state PLAYING/PAUSED/STARTING/ERROR, not busy, and an adjacent entry exists | `mos_audio_session_prev()` / `mos_audio_session_next()` |

Every control first reads a fresh snapshot and calls only the session hooks;
the existing Bluetooth-route and volume tiles keep calling the native
`mos_audio_route()` / `mos_audio_volume()` paths. Disabled controls are
non-clickable and lose their button hairline in 1-bit, so an idle/unavailable
card reads as plain labels rather than fake buttons.

Seek arithmetic is done in `uint64_t`. Forward adds 30 s and clamps to the
duration (when known) and to `UINT32_MAX`; backward subtracts only when the
position exceeds 30 s, otherwise stops at 0. No `uint32_t` sentinel can wrap.

Missing weak symbols degrade honestly: without `mos_audio_session_get` the card
says `No playback session` / `Unavailable` and no transport is clickable; a
missing individual hook leaves its control disabled. The harness covers the
unavailable-snapshot path through its stub; link-time removal of every session
symbol is not separately compiled.

## E-ink and timer policy

- No animation. The card requests one PARTIAL refresh only when a visible
  value changes: state, source, title, detail, button text/enabled or the 10 s
  position bucket. An unchanged poll (same bucket, same state/title) does not
  repaint.
- The visible control centre polls once a second when the snapshot hook is
  present. Recording and temporary service failures disable controls while
  polling continues. The next valid snapshot restores the appropriate controls.
  Closing the shade or yielding to the call overlay stops the timer.
- The call overlay notifies the shade with
  `mos_shell_shade_overlay_active_changed(true/false)`. While the overlay owns
  the screen polling stops; when it releases an open control centre the sheet
  is rebuilt (fresh snapshot) and the poll timer is rearmed. No timer callback
  survives close or overlay.
- On close the card clears its widget pointers with the sheet; the poll
  callback also checks shade kind, visibility and overlay capture before
  touching any label.

## Call overlay policy

`shell_overlay.c` calls `mos_audio_session_interrupt(MOS_AUDIO_INTERRUPT_CALL,
true/false)` when the session hook exists, with the old
`mos_audio_pause()` / `mos_audio_resume()` path only as a weak-symbol fallback.
The service owns pause, `USER_PAUSED`, route save/restore and resume; the shell
never resumes playback itself. An incoming call begins CALL and then RING
(`mos_audio_ring_start()`), so both reasons overlap; answering clears RING and
keeps CALL; hang-up ends CALL once after stopping RING. Duplicate CALL begin
(a caller update / answer) is not issued by the shell, and the service's
idempotent begin/end handles any duplicate at its boundary. A user pause during
a call sets `USER_PAUSED`, which wins over interruption-end auto-resume, so
playback stays paused after hang-up.

## Limits

- Queue/next/previous/EOF advance is implemented by the audio service
  (P1-03c); the shell only calls the native queue hooks and never polls an
  unloaded app or fabricates transport. A host without the queue capability
  keeps the honest unsupported caption and no Next/Previous controls.
- The card cannot start a new track; with an IDLE session Play is disabled
  because the shell has no play request in this slice.
- Volume and Bluetooth route remain service-current; the frontlight and
  transfer tiles are unchanged.
- The harness is a host renderer, not a device screenshot. Hardware audio,
  speaker/BT route switching, a real call/ring, and the emulator/reader/release
  gates remain maintainer-owned.

## Tests

`os/components/shell/preview/harness/build.sh` runs the `nowplaying` stage: every state, seeking, failed calls,
call overlap, and Next and Previous. It also writes `nowplaying-*.png`.

Not confirmed on a device: real playback, speaker and Bluetooth route changes, and a real call. The preview uses
stand-ins for the audio service.
