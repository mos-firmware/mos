#include "mos_audio_mp3.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "minimp3_ex.h"
#include "mos_audio.h"

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#define MP3_ALLOC(sz) heap_caps_malloc((sz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define MP3_FREE(p) heap_caps_free(p)
#else
#define MP3_ALLOC(sz) malloc(sz)
#define MP3_FREE(p) free(p)
#endif

/* Resampler constants match the vendor's AppAudioMp3Reader: a 64-phase,
 * 32-tap windowed-sinc low pass, which keeps 44.1/48 kHz material from aliasing
 * when it lands on the chip's 16 kHz I2S bus. */
#define RS_TAPS 32
#define RS_PHASES 64
#define RS_OUT_MAX (MINIMP3_MAX_SAMPLES_PER_FRAME * 2) /* 8 kHz source upsamples 2x */
#define RS_HIST_MAX 2048
#define DEFAULT_OUT_RATE 16000

typedef struct {
    int in_rate;
    int out_rate;
    float filter[RS_PHASES * RS_TAPS];
    int16_t hist[RS_HIST_MAX];
    size_t hist_len;
    uint64_t hist_base;    /* absolute source sample index of hist[0] */
    uint64_t input_samples;/* source samples appended since open/seek */
    uint64_t next_sample;  /* output cursor in 1/16000 sample units */
    bool ended;
} mos_rs_t;

struct mos_mp3 {
    FILE* f;
    uint64_t file_size;
    uint64_t file_pos; /* absolute read position for the io callbacks */
    uint64_t start_offset;
    bool io_failed;
    bool ended;
    bool opened;
    char error[64];

    mp3dec_ex_t dec;
    mp3dec_io_t io;

    mos_rs_t rs;
    int16_t frame_mono[MINIMP3_MAX_SAMPLES_PER_FRAME];
    int16_t rs_out[RS_OUT_MAX];
    size_t rs_out_len;
    size_t rs_out_pos;

    uint32_t seek_base_ms;
    uint32_t last_duration_ms;
};

/* ---- minimp3 io callbacks ------------------------------------------------- */

static size_t mp3_read_cb(void* buf, size_t size, void* user_data) {
    mos_mp3_t* m = (mos_mp3_t*)user_data;
    if (m->file_pos >= m->file_size) {
        return 0;
    }
    if (size > m->file_size - m->file_pos) {
        size = (size_t)(m->file_size - m->file_pos);
    }
    const size_t got = fread(buf, 1, size, m->f);
    if (got < size && ferror(m->f)) {
        m->io_failed = true;
    }
    m->file_pos += got;
    return got;
}

static int mp3_seek_cb(uint64_t position, void* user_data) {
    mos_mp3_t* m = (mos_mp3_t*)user_data;
    if (position > m->file_size) {
        return -1;
    }
    if (fseek(m->f, (long)position, SEEK_SET) != 0) {
        m->io_failed = true;
        return -1;
    }
    m->file_pos = position;
    return 0;
}

/* ---- resampler ------------------------------------------------------------ */

static void rs_configure(mos_rs_t* rs, int in_rate, int out_rate) {
    rs->in_rate = in_rate;
    rs->out_rate = out_rate;
    if (in_rate == out_rate) {
        return; /* native: bit-exact pass-through, no filter needed */
    }
    const float pi = 3.14159265358979323846f;
    /* Pre-filter before decimation, with a transition band reserved for the
     * finite kernel length. Same coefficients as the vendor reader. */
    const float cutoff = 0.9f * fminf(1.0f, (float)out_rate / (float)in_rate);
    float* filter = rs->filter;
    for (int phase = 0; phase < RS_PHASES; ++phase) {
        float sum = 0;
        for (int tap = 0; tap < RS_TAPS; ++tap) {
            const float x = (float)tap - (float)(RS_TAPS / 2 - 1) - (float)phase / (float)RS_PHASES;
            const float sinc = fabsf(x) < 1e-6f ? cutoff : sinf(pi * cutoff * x) / (pi * x);
            const float window = 0.5f + 0.5f * cosf(pi * x / (float)(RS_TAPS / 2));
            const float value = sinc * window;
            filter[phase * RS_TAPS + tap] = value;
            sum += value;
        }
        for (int tap = 0; tap < RS_TAPS; ++tap) {
            filter[phase * RS_TAPS + tap] /= sum;
        }
    }
}

static void rs_reset(mos_rs_t* rs, int in_rate, int out_rate) {
    rs->hist_len = 0;
    rs->hist_base = 0;
    rs->input_samples = 0;
    rs->next_sample = 0;
    rs->ended = false;
    rs_configure(rs, in_rate, out_rate);
}

/* Append mono source samples and produce as many output-rate samples as the
 * input allows. Emits the filter tail once `eof` is set; a native-rate stream
 * (in == out) is copied without filtering. */
static size_t rs_feed(mos_rs_t* rs, const int16_t* in, size_t count, bool eof, int16_t* out, size_t out_cap) {
    if (count > RS_HIST_MAX - rs->hist_len) {
        /* Should not happen: the caller compacts every frame. Keep the newest. */
        const size_t drop = count - (RS_HIST_MAX - rs->hist_len);
        if (drop >= rs->hist_len) {
            rs->hist_len = 0;
        } else {
            memmove(rs->hist, rs->hist + drop, (rs->hist_len - drop) * sizeof(int16_t));
            rs->hist_len -= drop;
        }
        rs->hist_base += drop;
    }
    if (count > 0) {
        memcpy(rs->hist + rs->hist_len, in, count * sizeof(int16_t));
    }
    rs->hist_len += count;
    rs->input_samples += count;
    rs->ended = eof;

    if (rs->in_rate == rs->out_rate) {
        const size_t n = count < out_cap ? count : out_cap;
        if (n > 0) {
            memcpy(out, in, n * sizeof(int16_t));
        }
        rs->hist_len = 0;
        return n;
    }

    uint64_t center = rs->next_sample / (uint64_t)rs->out_rate;
    uint32_t fraction = (uint32_t)(rs->next_sample % (uint64_t)rs->out_rate);
    const uint32_t step = (uint32_t)(rs->in_rate / rs->out_rate);
    const uint32_t remainder = (uint32_t)(rs->in_rate % rs->out_rate);
    const uint64_t limit =
        eof ? rs->input_samples : (rs->input_samples > RS_TAPS / 2 ? rs->input_samples - RS_TAPS / 2 : 0);

    size_t produced = 0;
    while (center < limit && produced < out_cap) {
        const size_t phase = (size_t)((uint64_t)fraction * RS_PHASES / (uint64_t)rs->out_rate);
        const float* coefficients = rs->filter + phase * RS_TAPS;
        const int64_t first = (int64_t)center - (RS_TAPS / 2 - 1);
        /* One clamp per output sample against the retained history window. */
        const int begin =
            (int)((first < (int64_t)rs->hist_base) ? (int64_t)rs->hist_base - first : 0);
        const int end = (int)(((int64_t)rs->input_samples - first) < RS_TAPS
                                  ? (int64_t)rs->input_samples - first
                                  : RS_TAPS);
        float value = 0;
        if (begin < end) {
            const int16_t* src = rs->hist + (size_t)(first + begin - (int64_t)rs->hist_base);
            for (int tap = begin; tap < end; ++tap) {
                value += (float)(*src++) * coefficients[tap];
            }
        }
        const long rounded = lroundf(value);
        out[produced++] = (int16_t)(rounded > 32767 ? 32767 : rounded < -32768 ? -32768 : rounded);

        center += step;
        fraction += remainder;
        if (fraction >= (uint32_t)rs->out_rate) {
            fraction -= (uint32_t)rs->out_rate;
            ++center;
        }
    }
    rs->next_sample = center * (uint64_t)rs->out_rate + fraction;

    /* Drop history no future output can reference. */
    const uint64_t keep_from = rs->input_samples > RS_TAPS / 2 ? rs->input_samples - RS_TAPS / 2 : 0;
    const uint64_t discard_until = center > RS_TAPS / 2 ? center - RS_TAPS / 2 : 0;
    const uint64_t base = discard_until > keep_from ? discard_until : keep_from;
    if (base > rs->hist_base) {
        const size_t drop = (size_t)(base - rs->hist_base);
        if (drop >= rs->hist_len) {
            rs->hist_len = 0;
        } else {
            memmove(rs->hist, rs->hist + drop, (rs->hist_len - drop) * sizeof(int16_t));
            rs->hist_len -= drop;
        }
        rs->hist_base = base;
    }
    return produced;
}

/* ---- reader --------------------------------------------------------------- */

static void set_error(mos_mp3_t* m, const char* text) {
    snprintf(m->error, sizeof(m->error), "%s", text);
}

mos_mp3_t* mos_mp3_open(const char* path) {
    if (path == NULL) {
        return NULL;
    }
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    const long size = ftell(f);
    if (size <= 0) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }

    mos_mp3_t* m = (mos_mp3_t*)MP3_ALLOC(sizeof(*m));
    if (m == NULL) {
        fclose(f);
        return NULL;
    }
    memset(m, 0, sizeof(*m));
    m->f = f;
    m->file_size = (uint64_t)size;
    m->io.read = mp3_read_cb;
    m->io.read_data = m;
    m->io.seek = mp3_seek_cb;
    m->io.seek_data = m;

    /* DO_NOT_SCAN: stop after the first frame (info + optional VBR tag).
     * SEEK_TO_BYTE: mp3dec_ex_seek(position) is a byte offset in this file. */
    const int rc = mp3dec_ex_open_cb(&m->dec, &m->io, MP3D_DO_NOT_SCAN | MP3D_SEEK_TO_BYTE);
    if (rc != 0 || m->io_failed) {
        set_error(m, rc == MP3D_E_MEMORY ? "minimp3 out of memory" : "not an MP3 file");
        mp3dec_ex_close(&m->dec); /* frees the io buffer when one was allocated */
        fclose(f);
        MP3_FREE(m);
        return NULL;
    }
    const mp3dec_frame_info_t* info = &m->dec.info;
    if (info->layer != 3 || info->hz < 8000 || info->hz > 48000 ||
        (info->channels != 1 && info->channels != 2) || info->bitrate_kbps <= 0) {
        set_error(m, "unsupported MP3 stream");
        mp3dec_ex_close(&m->dec);
        fclose(f);
        MP3_FREE(m);
        return NULL;
    }
    m->start_offset = m->dec.start_offset;
    m->opened = true;
    rs_reset(&m->rs, info->hz, DEFAULT_OUT_RATE);

    /* Duration: exact when the file carries a Xing/VBRI frame count, otherwise
     * a CBR estimate from the first frame's bitrate. */
    m->last_duration_ms = 0;
    if (m->dec.samples > 0 && info->channels > 0) {
        const uint64_t per_ch = m->dec.samples / (uint64_t)info->channels;
        m->last_duration_ms = (uint32_t)(per_ch * 1000u / (uint32_t)info->hz);
    } else if (info->bitrate_kbps > 0) {
        const uint64_t bytes = m->file_size > m->start_offset ? m->file_size - m->start_offset : 0;
        m->last_duration_ms = (uint32_t)(bytes * 8u / (uint64_t)info->bitrate_kbps);
    }
    return m;
}

void mos_mp3_close(mos_mp3_t* m) {
    if (m == NULL) {
        return;
    }
    if (m->opened) {
        mp3dec_ex_close(&m->dec);
    }
    if (m->f != NULL) {
        fclose(m->f);
    }
    MP3_FREE(m);
}

int mos_mp3_get_info(const mos_mp3_t* m, mos_mp3_info_t* out) {
    if (m == NULL || out == NULL || !m->opened) {
        return MOS_AUDIO_EINVAL;
    }
    out->sample_rate = m->dec.info.hz;
    out->channels = m->dec.info.channels;
    out->bitrate_kbps = m->dec.info.bitrate_kbps;
    out->duration_ms = m->last_duration_ms;
    out->file_size = m->file_size;
    out->start_offset = m->start_offset;
    return MOS_AUDIO_OK;
}

int mos_mp3_set_output_rate(mos_mp3_t* m, int rate) {
    if (m == NULL || !m->opened) {
        return MOS_AUDIO_EINVAL;
    }
    if (rate <= 0) {
        rate = DEFAULT_OUT_RATE;
    }
    if (rate != DEFAULT_OUT_RATE && rate != m->dec.info.hz) {
        return MOS_AUDIO_EUNSUPPORTED;
    }
    if (m->rs.out_rate == rate) {
        return MOS_AUDIO_OK;
    }
    rs_reset(&m->rs, m->dec.info.hz, rate);
    m->rs_out_len = m->rs_out_pos = 0;
    return MOS_AUDIO_OK;
}

int mos_mp3_output_rate(const mos_mp3_t* m) {
    return m == NULL ? 0 : m->rs.out_rate;
}

int mos_mp3_seek_ms(mos_mp3_t* m, uint32_t position_ms) {    if (m == NULL || !m->opened) {
        return MOS_AUDIO_EINVAL;
    }
    uint64_t target;
    if (position_ms == 0) {
        target = m->start_offset;
    } else {
        const uint64_t bytes = (uint64_t)m->dec.info.bitrate_kbps * position_ms / 8u;
        target = m->start_offset + bytes;
        if (target > m->file_size) {
            target = m->file_size;
        }
    }
    if (mp3dec_ex_seek(&m->dec, target) != 0) {
        set_error(m, "seek failed");
        return MOS_AUDIO_EIO;
    }
    m->ended = false;
    m->io_failed = false;
    m->rs_out_len = m->rs_out_pos = 0;
    rs_reset(&m->rs, m->dec.info.hz, m->rs.out_rate > 0 ? m->rs.out_rate : DEFAULT_OUT_RATE);
    /* The frame starts at or after the byte target; for CBR this is the
     * requested millisecond, for VBR it is frame-aligned. */
    m->seek_base_ms = position_ms == 0 ? 0 : (uint32_t)((uint64_t)(target - m->start_offset) * 8u /
                                                       (uint64_t)m->dec.info.bitrate_kbps);
    m->file_pos = target;
    return MOS_AUDIO_OK;
}

uint32_t mos_mp3_position_ms(const mos_mp3_t* m) {
    if (m == NULL || !m->opened || m->dec.info.hz <= 0) {
        return 0;
    }
    const uint64_t decoded = m->rs.input_samples * 1000u / (uint64_t)m->dec.info.hz;
    return m->seek_base_ms + (uint32_t)decoded;
}

uint64_t mos_mp3_byte_offset(const mos_mp3_t* m) {
    return m == NULL ? 0 : m->file_pos;
}

/* Decodes one source frame into the internal 16 kHz buffer. Returns 1 when
 * samples are available in rs_out, 0 at end of file (after flushing the
 * resampler tail), or a negative code. */
static int decode_frame(mos_mp3_t* m) {
    if (m->ended) {
        return 0;
    }
    for (;;) {
        mp3d_sample_t* frame = NULL;
        mp3dec_frame_info_t info;
        memset(&info, 0, sizeof(info));
        const size_t samples = mp3dec_ex_read_frame(&m->dec, &frame, &info, MINIMP3_MAX_SAMPLES_PER_FRAME);
        if (m->io_failed || m->dec.last_error == MP3D_E_IOERROR) {
            set_error(m, "SD read failed");
            return MOS_AUDIO_EIO;
        }
        if (m->dec.last_error != 0) {
            set_error(m, "MP3 decode failed");
            return MOS_AUDIO_EIO;
        }
        if (samples == 0 || frame == NULL) {
            m->ended = true;
            /* Emit the filter tail once; a 16 kHz stream has none. */
            const size_t tail = rs_feed(&m->rs, NULL, 0, true, m->rs_out, RS_OUT_MAX);
            m->rs_out_len = tail;
            m->rs_out_pos = 0;
            return tail > 0 ? 1 : 0;
        }
        if (info.hz != m->dec.info.hz || info.channels != m->dec.info.channels) {
            set_error(m, "MP3 stream changed format");
            return MOS_AUDIO_EIO;
        }
        const size_t count = samples / (size_t)info.channels;
        if (count == 0) {
            continue;
        }
        if (info.channels == 1) {
            memcpy(m->frame_mono, frame, count * sizeof(int16_t));
        } else {
            for (size_t i = 0; i < count; ++i) {
                m->frame_mono[i] = (int16_t)(((int32_t)frame[2 * i] + (int32_t)frame[2 * i + 1]) / 2);
            }
        }
        const size_t produced = rs_feed(&m->rs, m->frame_mono, count, false, m->rs_out, RS_OUT_MAX);
        if (produced == 0) {
            continue; /* 44.1 kHz first frame yields nothing until the window fills */
        }
        m->rs_out_len = produced;
        m->rs_out_pos = 0;
        return 1;
    }
}

int mos_mp3_next(mos_mp3_t* m, int16_t* out, int max_samples) {
    if (m == NULL || out == NULL || !m->opened) {
        return MOS_AUDIO_EINVAL;
    }
    if (max_samples <= 0) {
        return MOS_AUDIO_EINVAL;
    }
    int total = 0;
    while (total < max_samples) {
        if (m->rs_out_pos < m->rs_out_len) {
            size_t n = m->rs_out_len - m->rs_out_pos;
            if (n > (size_t)(max_samples - total)) {
                n = (size_t)(max_samples - total);
            }
            memcpy(out + total, m->rs_out + m->rs_out_pos, n * sizeof(int16_t));
            m->rs_out_pos += n;
            total += (int)n;
            continue;
        }
        const int rc = decode_frame(m);
        if (rc < 0) {
            return rc;
        }
        if (rc == 0) {
            break;
        }
    }
    return total;
}

bool mos_mp3_at_end(const mos_mp3_t* m) {
    return m == NULL ? true : m->ended;
}

const char* mos_mp3_error(const mos_mp3_t* m) {
    return m == NULL ? "no reader" : m->error;
}
