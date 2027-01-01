#pragma once
/* Service-owned background audio session contract (P1-03a).
 *
 * The audio service owns the single active playback session and all policy
 * transitions (source replacement, remembered music, pause/resume, route and
 * volume, call/ringtone/recording arbitration). Native callers (shell control
 * centre, telephony/call overlay, voice capture) use these hooks directly;
 * apps observe/control the same session through the append-only ABI fields in
 * sdk/include/mos_api.h (MOS_CAP_AUDIO_SESSION, manifest "audio" permission).
 *
 * No app callbacks, file handles, decoder state or borrowed strings live in
 * the session model; the service copies path/title at start. Every hook is
 * safe from any task and returns MOS_AUDIO_* result codes (mos_audio.h):
 *   MOS_AUDIO_OK, MOS_AUDIO_EINVAL, MOS_AUDIO_EBUSY, MOS_AUDIO_ENOTREADY,
 *   MOS_AUDIO_ENOENT (missing file/SD), MOS_AUDIO_EIO / MOS_AUDIO_ERR.
 */
#include <stdbool.h>
#include <stdint.h>

#include "mos_api.h"
#include "mos_audio.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start (or replace) the active session track with an explicit source and
 * optional title. `path` follows mos_audio_play_file() rules (absolute or
 * relative to the SD root). title NULL/"" derives the basename of the path.
 * VOICE (wave/raw) is explicitly EUNSUPPORTED until P1-04; the MP3 backend
 * does not claim WAV. An accepted request is observed as STARTING until the
 * decoder acknowledges this generation, then PLAYING/PAUSED or ERROR (owned
 * error text in the snapshot). Validation failures preserve the prior
 * session state. Source replacement/remembered-music rules are in
 * docs/AUDIO-SESSIONS.md. */
int mos_audio_session_play(mos_audio_source_t source, const char* path, const char* title);

/* Transport hooks. They share the service mutex and update both the session
 * snapshot and the MP3 decoder/sink state. Busy while a call/ring/recording
 * interruption owns the audio path (see mos_audio_session_interrupt). */
int mos_audio_session_pause(void);
int mos_audio_session_resume(void);
int mos_audio_session_stop(void);
int mos_audio_session_seek(uint32_t position_ms);

/* Restore the remembered Music track (path/title/position/duration) after a
 * Book or Voice Note replaced it. Current route and volume are kept; play or
 * pause follows the remembered user-pause flag. Fails EINVAL when none is
 * remembered, EBUSY during an interruption, ENOENT if the file/SD is gone
 * (the remembered entry is then kept). */
int mos_audio_session_restore_music(void);

/* Audio arbitration. `reason` is exactly one MOS_AUDIO_INTERRUPT_CALL,
 * MOS_AUDIO_INTERRUPT_RING or MOS_AUDIO_INTERRUPT_RECORD mask value. begin
 * pauses a playing session without forgetting the user's own pause state,
 * remembers the route and blocks new play/resume/route/restore; end clears
 * the reason, and when no interruption remains restores the route and resumes
 * only if the user had not paused. RECORD cannot begin during CALL/RING
 * (EBUSY). Idempotent duplicate begin/end returns OK without a revision bump.
 * ring_start()/ring_stop() wrap RING arbitration plus the synthesised tone. */
int mos_audio_session_interrupt(uint32_t reason, bool begin);

/* Owned queue transport (P1-03c). The service owns a bounded queue of copied
 * path/title entries for the active source (Music/Book); no app callback,
 * pointer or poll is needed to advance. Explicit next/prev accept the adjacent
 * entry (observed STARTING then PLAYING/ERROR), increment the snapshot's
 * counters and return OK; BUSY during an interruption; INVALID at the
 * first/last boundary; UNSUPPORTED with no owned queue for the active source,
 * for VOICE (single source) or when idle. With no queue these hooks keep the
 * old P1-03a UNSUPPORTED behavior with no state/counter mutation. EOF advances
 * automatically and the last-entry EOF ends the session as before. */
int mos_audio_session_next(void);
int mos_audio_session_prev(void);

/* Replace (count > 0) or clear (count == 0) the owned queue for source
 * MUSIC/BOOK. `queue` uses the public mos_audio_queue_t layout (the caller
 * validates struct_size/version/count/bounds/flags; the service copies every
 * entry and never keeps the pointer). It does not start/stop playback, is
 * EBUSY during an interruption and EUNSUPPORTED for VOICE. Entries that fail
 * length validation are EINVAL with no partial replacement. */
int mos_audio_session_queue_set(mos_audio_source_t source, const mos_audio_queue_t* queue,
                                uint32_t flags);
/* Start entry `index` of the source's owned queue, setting the current index
 * and replacing the active source. Missing/unopenable entries are accepted and
 * surface observed ERROR (metadata/text retained, index not skipped). */
int mos_audio_session_queue_start(mos_audio_source_t source, uint32_t index);
/* Owned queue snapshot (source/count/index); validation matches
 * mos_audio_session_get(): NULL/short/size mismatch -> MOS_ERR_INVALID, wrong
 * version -> MOS_ERR_UNSUPPORTED, output untouched on error. */
mos_result_t mos_audio_session_queue_info(mos_audio_queue_info_t* out, uint32_t out_size);
/* True when this service provides the owned-queue API (the runtime advertises
 * MOS_CAP_AUDIO_QUEUE only then; old hosts report false). */
bool mos_audio_session_queue_ready(void);

/* Copy an owned snapshot into caller storage. Validation matches the app ABI:
 * out != NULL, out_size >= sizeof, out->version == MOS_AUDIO_SESSION_VERSION,
 * out->struct_size == sizeof(mos_audio_session_t) == out_size. Returns MOS_OK,
 * MOS_ERR_INVALID (NULL/short/size mismatch) or MOS_ERR_UNSUPPORTED (version);
 * the caller buffer is untouched on error. */
mos_result_t mos_audio_session_get(mos_audio_session_t* out, uint32_t out_size);

/* True once mos_audio_init() has initialized the service session store. */
bool mos_audio_session_ready(void);

#ifdef __cplusplus
}
#endif
