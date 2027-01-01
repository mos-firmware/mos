#pragma once
/* Native microphone capture contract (P1-04).
 *
 * services/audio owns the 16 kHz mono 16-bit PCM WAV capture. The runtime
 * wrapper is the only app-facing gate (manifest "microphone" + public user
 * area write rules); native callers (shell, future system recorder) use these
 * hooks directly. The service writes the WAV transactionally (sibling
 * ".<name>.part" temp, patched header, rename on finish), enforces the
 * 30-minute bound, pauses a playing session through RECORD interruption,
 * refuses capture while CALL/RING owns the mic, honors in-call mute (records
 * silence), and stops on explicit stop, app release, system suspend and a new
 * call/ring. Recording never runs without the service's capture worker and
 * never survives app close.
 *
 * Result codes follow mos_audio.h (MOS_AUDIO_OK, MOS_AUDIO_EBUSY,
 * MOS_AUDIO_EINVAL, MOS_AUDIO_ENOENT, MOS_AUDIO_EIO, MOS_AUDIO_ENOTREADY,
 * MOS_AUDIO_EUNSUPPORTED). The app-facing snapshot is mos_microphone_info_t
 * (sdk/include/mos_api.h), versioned like the audio session snapshot.
 */
#include <stdbool.h>
#include <stdint.h>

#include "mos_api.h"
#include "mos_audio.h"

#ifdef __cplusplus
extern "C" {
#endif

/* True once the service (and its capture worker) is initialized. */
bool mos_audio_capture_ready(void);

/* Start recording to resolved path `path` (the audio service receives the
 * absolute SD path; the runtime has already enforced the manifest
 * "microphone" permission, "user-write" and public "user/" rules). `owner` is
 * the calling app id (NULL for native callers) and is matched by
 * mos_audio_capture_on_app_release(). flags must be 0. Accepted starts pause
 * the active playback session through the RECORD interruption; the call is
 * refused MOS_AUDIO_EBUSY while CALL/RING owns the mic or a capture is
 * already active, and MOS_AUDIO_EINVAL for a bad path/flags. */
int mos_audio_capture_start(const char* path, const char* owner, uint32_t flags);

/* Pause/resume the active capture without finalizing; EINVAL when idle. */
int mos_audio_capture_pause(bool paused);

/* Copy an owned, versioned snapshot (caller zeroes, sets struct_size/version
 * and passes out_size=sizeof(out)). NULL/short/size mismatch -> MOS_ERR_INVALID;
 * wrong version -> MOS_ERR_UNSUPPORTED; output untouched on error; no service
 * -> MOS_ERR_UNSUPPORTED. */
mos_result_t mos_audio_capture_info(mos_microphone_info_t* out, uint32_t out_size);

/* Stop and finalize the active capture as a valid WAV. Idempotent: returns
 * MOS_AUDIO_OK when nothing is recording or the recording already finished;
 * bounded wait for the writer; MOS_AUDIO_EIO if finalizing failed. */
int mos_audio_capture_stop(void);

/* Runtime lifecycle hooks. release stops only a recording owned by `app_id`;
 * suspend stops any recording. Neither stops a playback session directly. */
void mos_audio_capture_on_app_release(const char* app_id);
void mos_audio_capture_on_suspend(void);

#ifdef __cplusplus
}
#endif
