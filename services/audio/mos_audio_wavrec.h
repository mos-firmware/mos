/* Canonical WAV recorder for the audio service (P1-04).
 *
 * Pure C (stdio only) so the real production writer is host-tested like the
 * MP3 reader. Writes 16 kHz mono signed 16-bit PCM RIFF/WAVE (format tag 1)
 * transactionally: the header and PCM go to the sibling ".<name>.part" temp
 * file and the finished file is renamed to the requested name on
 * mos_wavrec_finish(). A failed or interrupted capture leaves only an
 * ignored ".part" file, never a truncated published WAV and never an
 * overwritten destination. No unbounded buffers: the stream is written in
 * caller-provided blocks and capped at 30 minutes (1,800,000 ms).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_WAVREC_OK 0
#define MOS_WAVREC_ERR (-1)
#define MOS_WAVREC_FULL (-2)

#define MOS_WAVREC_RATE 16000
#define MOS_WAVREC_CHANNELS 1
#define MOS_WAVREC_BITS 16
#define MOS_WAVREC_BYTES_PER_MS 32u /* 16000 Hz * 2 bytes / 1000 */
#define MOS_WAVREC_MAX_MS 1800000u  /* 30 minutes per note */
#define MOS_WAVREC_MAX_BYTES ((uint64_t)MOS_WAVREC_MAX_MS * MOS_WAVREC_BYTES_PER_MS)
#define MOS_WAVREC_ERROR_BYTES 64
#define MOS_WAVREC_PATH_BYTES 512

typedef struct mos_wavrec mos_wavrec_t;

/* Open `path` (any path with a basename; the audio service passes a resolved
 * SD path) and create the sibling temp file. `max_data_bytes` is the PCM byte
 * budget, clamped to MOS_WAVREC_MAX_BYTES. Fails without touching the
 * requested destination if it or the temp already exists, or on any open or
 * header-write error. Bounded error text is copied into `err` (optional).
 * Returns NULL on failure. */
mos_wavrec_t* mos_wavrec_open(const char* path, uint64_t max_data_bytes, char* err,
                              size_t errlen);

/* Append mono 16-bit samples. Returns MOS_WAVREC_OK (including when only the
 * remaining budget was written and the recording is now full), MOS_WAVREC_FULL
 * when no further sample fits, or MOS_WAVREC_ERR on write failure. */
int mos_wavrec_write(mos_wavrec_t* rec, const int16_t* pcm, size_t samples);

/* Recorded duration derived from the PCM bytes actually written. */
uint32_t mos_wavrec_elapsed_ms(const mos_wavrec_t* rec);
/* Peak absolute amplitude of the last accepted block, 0..32767. */
uint32_t mos_wavrec_peak(const mos_wavrec_t* rec);
bool mos_wavrec_full(const mos_wavrec_t* rec);

/* Patch the RIFF/data sizes, flush, close, then rename temp -> requested
 * path. Frees `rec` in every case. On failure the destination is untouched and
 * the temp file is left in place (readers ignore ".part") with bounded error
 * text in `err`. Returns MOS_WAVREC_OK or MOS_WAVREC_ERR. */
int mos_wavrec_finish(mos_wavrec_t* rec, char* err, size_t errlen);

/* Close and remove the temp file; the destination is never created. Frees
 * `rec`. Used when a capture is cancelled before any finalized output. */
void mos_wavrec_abort(mos_wavrec_t* rec);

/* Deterministic temp sibling path for `path`: ".<basename>.part" in the same
 * folder. Returns false when the result would not fit MOS_WAVREC_PATH_BYTES. */
bool mos_wavrec_temp_path(const char* path, char* out, size_t cap);

#ifdef __cplusplus
}
#endif
