/* MP3 file reader for the local player: minimp3 streaming, byte seek, mono
 * 16 kHz output.
 *
 * This module deliberately has no ESP-IDF dependency: it uses stdio (FAT VFS on
 * the device, plain files in the host test) and the vendored minimp3. That is
 * what makes the seeking/streaming logic testable off-device.
 *
 * The file is opened with MP3D_DO_NOT_SCAN, so minimp3 stops after the first
 * frame: no full-file index, no multi-second scan before playback starts, and
 * memory stays bounded for hour-long audiobooks. Duration comes from a Xing/VBRI
 * header when present, otherwise from the first frame's bitrate (CBR files).
 * Seeking is a byte offset, which is exact for CBR and frame-aligned for VBR.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mos_mp3 mos_mp3_t;

typedef struct {
    int sample_rate;       /* source rate (8k..48k) */
    int channels;          /* 1 or 2 */
    int bitrate_kbps;      /* first frame */
    uint32_t duration_ms;  /* 0 when neither a tag nor a usable bitrate exists */
    uint64_t file_size;
    uint64_t start_offset; /* first MP3 byte, after ID3v2 */
} mos_mp3_info_t;

/* Returns NULL on failure (missing file, not an MP3, out of memory). */
mos_mp3_t* mos_mp3_open(const char* path);
void mos_mp3_close(mos_mp3_t* mp3);

int mos_mp3_get_info(const mos_mp3_t* mp3, mos_mp3_info_t* out);

/* Output rate: 16000 (default) resamples; passing the source rate bypasses the
 * resampler (native, bit-exact). Any other rate returns MOS_AUDIO_EUNSUPPORTED.
 * Call right after open/seek: it restarts the resampler and the position. */
int mos_mp3_set_output_rate(mos_mp3_t* mp3, int rate);
int mos_mp3_output_rate(const mos_mp3_t* mp3);

/* Seek to a position in milliseconds. Clamped to the file. 0 on success. */
int mos_mp3_seek_ms(mos_mp3_t* mp3, uint32_t position_ms);

/* Played position: seek target plus decoded source samples. */
uint32_t mos_mp3_position_ms(const mos_mp3_t* mp3);

/* Absolute byte offset the decoder is reading at. */
uint64_t mos_mp3_byte_offset(const mos_mp3_t* mp3);

/* Decode up to max_samples mono samples at 16 kHz. Returns the number of
 * samples written (>0), 0 at end of file, or a negative MOS_AUDIO_* code.
 * Any max_samples works: a source frame is decoded into an internal buffer and
 * handed out in pieces, so short reads never lose audio. */
int mos_mp3_next(mos_mp3_t* mp3, int16_t* out, int max_samples);

bool mos_mp3_at_end(const mos_mp3_t* mp3);
const char* mos_mp3_error(const mos_mp3_t* mp3);

#ifdef __cplusplus
}
#endif
