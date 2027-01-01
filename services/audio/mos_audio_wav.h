/* Canonical PCM WAV reader for the audio service (P1-04).
 *
 * Pure C (stdio only), like the MP3 reader, so the real production decoder is
 * host-tested. Accepts only the Voice Notes format: RIFF/WAVE, PCM format tag
 * 1, mono, 16,000 Hz, signed 16-bit little-endian. Anything else is rejected
 * with bounded error text (the session then reports observed ERROR, never a
 * fake PLAYING). No raw PCM (headerless) playback in v1. Streams from the
 * data chunk with a bounded seek; no whole-file buffer.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mos_wav mos_wav_t;

typedef struct {
    int sample_rate;       /* 16000 for accepted files */
    int channels;          /* 1 */
    int bits;              /* 16 */
    uint32_t duration_ms;
    uint64_t file_size;
    uint64_t start_offset; /* first PCM byte in the file */
} mos_wav_info_t;

#define MOS_WAV_ERROR_BYTES 64

/* Returns NULL on failure; bounded reason copied into err (optional). */
mos_wav_t* mos_wav_open(const char* path, char* err, size_t errlen);
void mos_wav_close(mos_wav_t* wav);

int mos_wav_get_info(const mos_wav_t* wav, mos_wav_info_t* out);

/* Only 16000 Hz is supported (the canonical format is not resampled). */
int mos_wav_set_output_rate(mos_wav_t* wav, int rate);

/* Seek by time (clamped to the data chunk and sample-aligned). */
int mos_wav_seek_ms(mos_wav_t* wav, uint32_t position_ms);
uint32_t mos_wav_position_ms(const mos_wav_t* wav);
uint64_t mos_wav_byte_offset(const mos_wav_t* wav);

/* Decode up to max_samples mono samples into out. Returns samples (>0), 0 at
 * end of data, or a negative MOS_AUDIO_* code on a read error. */
int mos_wav_next(mos_wav_t* wav, int16_t* out, int max_samples);

bool mos_wav_at_end(const mos_wav_t* wav);
const char* mos_wav_error(const mos_wav_t* wav);

#ifdef __cplusplus
}
#endif
