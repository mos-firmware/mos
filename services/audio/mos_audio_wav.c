#include "mos_audio_wav.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mos_audio.h"

#define MOS_WAV_HEADER_BYTES 12
#define MOS_WAV_CHUNK_HEADER_BYTES 8
#define MOS_WAV_MAX_CHUNKS 64

struct mos_wav {
    FILE* file;
    uint64_t file_size;
    uint64_t data_start;
    uint64_t data_size; /* even byte count of PCM */
    uint64_t data_pos;
    char error[MOS_WAV_ERROR_BYTES];
};

static uint16_t le16(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void set_err(char* err, size_t errlen, const char* text) {
    if (err != NULL && errlen > 0) {
        snprintf(err, errlen, "%s", text != NULL ? text : "");
    }
}

static bool read_at(FILE* f, uint64_t offset, void* out, size_t bytes) {
    if (fseek(f, (long)offset, SEEK_SET) != 0) {
        return false;
    }
    return fread(out, 1, bytes, f) == bytes;
}

mos_wav_t* mos_wav_open(const char* path, char* err, size_t errlen) {
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    if (path == NULL || path[0] == '\0') {
        set_err(err, errlen, "bad WAV path");
        return NULL;
    }
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        set_err(err, errlen, "cannot open WAV");
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        set_err(err, errlen, "cannot open WAV");
        return NULL;
    }
    const long end = ftell(f);
    if (end < (long)MOS_WAV_HEADER_BYTES) {
        fclose(f);
        set_err(err, errlen, "bad WAV header");
        return NULL;
    }
    const uint64_t file_size = (uint64_t)end;
    uint8_t head[MOS_WAV_HEADER_BYTES];
    if (!read_at(f, 0, head, sizeof(head)) || memcmp(head, "RIFF", 4) != 0 ||
        memcmp(head + 8, "WAVE", 4) != 0) {
        fclose(f);
        set_err(err, errlen, "bad WAV header");
        return NULL;
    }

    bool have_fmt = false;
    bool have_data = false;
    uint64_t data_start = 0;
    uint64_t data_size = 0;
    uint64_t pos = MOS_WAV_HEADER_BYTES;
    for (int chunk = 0; chunk < MOS_WAV_MAX_CHUNKS && pos + MOS_WAV_CHUNK_HEADER_BYTES <= file_size;
         ++chunk) {
        uint8_t ch[MOS_WAV_CHUNK_HEADER_BYTES];
        if (!read_at(f, pos, ch, sizeof(ch))) {
            break;
        }
        const uint64_t size = le32(ch + 4);
        const uint64_t body = pos + MOS_WAV_CHUNK_HEADER_BYTES;
        if (memcmp(ch, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (size < sizeof(fmt) || body + sizeof(fmt) > file_size || !read_at(f, body, fmt, sizeof(fmt))) {
                fclose(f);
                set_err(err, errlen, "bad WAV header");
                return NULL;
            }
            const uint16_t format = le16(fmt + 0);
            const uint16_t channels = le16(fmt + 2);
            const uint32_t rate = le32(fmt + 4);
            const uint32_t byte_rate = le32(fmt + 8);
            const uint16_t block_align = le16(fmt + 12);
            const uint16_t bits = le16(fmt + 14);
            if (format != 1u || channels != 1u || rate != 16000u || bits != 16u ||
                block_align != 2u || byte_rate != 32000u) {
                fclose(f);
                set_err(err, errlen, "unsupported WAV format");
                return NULL;
            }
            have_fmt = true;
        } else if (memcmp(ch, "data", 4) == 0) {
            if (body > file_size) {
                fclose(f);
                set_err(err, errlen, "bad WAV header");
                return NULL;
            }
            const uint64_t avail = file_size - body;
            data_start = body;
            data_size = size > avail ? avail : size;
            have_data = true;
        }
        if (have_fmt && have_data) {
            break;
        }
        const uint64_t next = body + size + (size & 1u);
        if (next <= pos || next > file_size) {
            break;
        }
        pos = next;
    }
    if (!have_fmt || !have_data) {
        fclose(f);
        set_err(err, errlen, "bad WAV header");
        return NULL;
    }
    data_size &= ~(uint64_t)1u;
    mos_wav_t* w = calloc(1, sizeof(*w));
    if (w == NULL) {
        fclose(f);
        set_err(err, errlen, "no memory for WAV");
        return NULL;
    }
    w->file = f;
    w->file_size = file_size;
    w->data_start = data_start;
    w->data_size = data_size;
    w->data_pos = 0;
    /* Position the stream at the first PCM byte; normal reads stay sequential. */
    if (data_size > 0 && fseek(f, (long)data_start, SEEK_SET) != 0) {
        fclose(f);
        free(w);
        set_err(err, errlen, "cannot seek WAV");
        return NULL;
    }
    return w;
}

void mos_wav_close(mos_wav_t* wav) {
    if (wav == NULL) {
        return;
    }
    if (wav->file != NULL) {
        fclose(wav->file);
    }
    free(wav);
}

int mos_wav_get_info(const mos_wav_t* wav, mos_wav_info_t* out) {
    if (wav == NULL || out == NULL) {
        return MOS_AUDIO_EINVAL;
    }
    memset(out, 0, sizeof(*out));
    out->sample_rate = 16000;
    out->channels = 1;
    out->bits = 16;
    out->duration_ms = (uint32_t)(wav->data_size / 32u);
    out->file_size = wav->file_size;
    out->start_offset = wav->data_start;
    return MOS_AUDIO_OK;
}

int mos_wav_set_output_rate(mos_wav_t* wav, int rate) {
    if (wav == NULL) {
        return MOS_AUDIO_EINVAL;
    }
    /* The canonical format is already 16 kHz; no resampler is provided. */
    return rate == 16000 ? MOS_AUDIO_OK : MOS_AUDIO_EUNSUPPORTED;
}

int mos_wav_seek_ms(mos_wav_t* wav, uint32_t position_ms) {
    if (wav == NULL) {
        return MOS_AUDIO_EINVAL;
    }
    uint64_t target = (uint64_t)position_ms * 32u;
    if (target > wav->data_size) {
        target = wav->data_size;
    }
    target &= ~(uint64_t)1u;
    if (fseek(wav->file, (long)(wav->data_start + target), SEEK_SET) != 0) {
        snprintf(wav->error, sizeof(wav->error), "%s", "WAV seek failed");
        return MOS_AUDIO_EIO;
    }
    wav->data_pos = target;
    return MOS_AUDIO_OK;
}

uint32_t mos_wav_position_ms(const mos_wav_t* wav) {
    return wav != NULL ? (uint32_t)(wav->data_pos / 32u) : 0;
}

uint64_t mos_wav_byte_offset(const mos_wav_t* wav) {
    return wav != NULL ? wav->data_start + wav->data_pos : 0;
}

int mos_wav_next(mos_wav_t* wav, int16_t* out, int max_samples) {
    if (wav == NULL || out == NULL || max_samples <= 0) {
        return MOS_AUDIO_EINVAL;
    }
    if (wav->data_pos >= wav->data_size) {
        return 0;
    }
    uint64_t remain = (wav->data_size - wav->data_pos) / 2u;
    if ((uint64_t)max_samples < remain) {
        remain = (uint64_t)max_samples;
    }
    if (remain == 0) {
        return 0;
    }
    const size_t got = fread(out, sizeof(int16_t), (size_t)remain, wav->file);
    if (got == 0) {
        if (ferror(wav->file)) {
            snprintf(wav->error, sizeof(wav->error), "%s", "WAV read failed");
            return MOS_AUDIO_EIO;
        }
        return 0;
    }
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    for (size_t i = 0; i < got; ++i) {
        const uint16_t v = (uint16_t)out[i];
        out[i] = (int16_t)((v >> 8) | (v << 8));
    }
#endif
    wav->data_pos += (uint64_t)got * 2u;
    return (int)got;
}

bool mos_wav_at_end(const mos_wav_t* wav) {
    return wav == NULL || wav->data_pos >= wav->data_size;
}

const char* mos_wav_error(const mos_wav_t* wav) {
    return wav != NULL ? wav->error : "";
}
