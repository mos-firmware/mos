#include "mos_audio_wavrec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct mos_wavrec {
    FILE* file;
    char path[MOS_WAVREC_PATH_BYTES];
    char temp[MOS_WAVREC_PATH_BYTES];
    uint64_t data_bytes;
    uint64_t max_bytes;
    uint32_t peak;
    bool full;
    bool failed;
};

static void put_u16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_u32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wav_header(uint8_t header[44], uint32_t data_bytes) {
    memcpy(header + 0, "RIFF", 4);
    put_u32(header + 4, 36u + data_bytes);
    memcpy(header + 8, "WAVE", 4);
    memcpy(header + 12, "fmt ", 4);
    put_u32(header + 16, 16u);
    put_u16(header + 20, 1u); /* PCM */
    put_u16(header + 22, MOS_WAVREC_CHANNELS);
    put_u32(header + 24, MOS_WAVREC_RATE);
    put_u32(header + 28, MOS_WAVREC_RATE * MOS_WAVREC_CHANNELS * (MOS_WAVREC_BITS / 8));
    put_u16(header + 32, MOS_WAVREC_CHANNELS * (MOS_WAVREC_BITS / 8));
    put_u16(header + 34, MOS_WAVREC_BITS);
    memcpy(header + 36, "data", 4);
    put_u32(header + 40, data_bytes);
}

static bool fail(char* err, size_t errlen, const char* text) {
    if (err != NULL && errlen > 0) {
        snprintf(err, errlen, "%s", text != NULL ? text : "");
    }
    return false;
}

bool mos_wavrec_temp_path(const char* path, char* out, size_t cap) {
    if (path == NULL || out == NULL || cap == 0) {
        return false;
    }
    const size_t len = strlen(path);
    const char* slash = strrchr(path, '/');
    const size_t dir_len = slash != NULL ? (size_t)(slash - path + 1) : 0;
    const char* base = path + dir_len;
    if (len == 0 || base[0] == '\0' || base[0] == '.') {
        return false;
    }
    const size_t base_len = strlen(base);
    /* dir + "." + base + ".part" + NUL */
    if (len + 1 + 5 + 1 > cap || len >= MOS_WAVREC_PATH_BYTES) {
        return false;
    }
    memcpy(out, path, dir_len);
    out[dir_len] = '.';
    memcpy(out + dir_len + 1, base, base_len);
    memcpy(out + dir_len + 1 + base_len, ".part", 6);
    return true;
}

static bool exists(const char* path) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    fclose(f);
    return true;
}

mos_wavrec_t* mos_wavrec_open(const char* path, uint64_t max_data_bytes, char* err,
                              size_t errlen) {
    char temp[MOS_WAVREC_PATH_BYTES];
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    if (path == NULL || path[0] == '\0' || strlen(path) >= MOS_WAVREC_PATH_BYTES) {
        fail(err, errlen, "path too long");
        return NULL;
    }
    if (!mos_wavrec_temp_path(path, temp, sizeof(temp))) {
        fail(err, errlen, "invalid recording path");
        return NULL;
    }
    if (exists(path)) {
        fail(err, errlen, "destination exists");
        return NULL;
    }
    if (exists(temp)) {
        fail(err, errlen, "partial recording exists");
        return NULL;
    }
    if (max_data_bytes > MOS_WAVREC_MAX_BYTES) {
        max_data_bytes = MOS_WAVREC_MAX_BYTES;
    }
    mos_wavrec_t* rec = calloc(1, sizeof(*rec));
    if (rec == NULL) {
        fail(err, errlen, "no memory for recording");
        return NULL;
    }
    rec->max_bytes = max_data_bytes;
    snprintf(rec->path, sizeof(rec->path), "%s", path);
    snprintf(rec->temp, sizeof(rec->temp), "%s", temp);
    rec->file = fopen(rec->temp, "wb");
    if (rec->file == NULL) {
        fail(err, errlen, "cannot create recording file");
        free(rec);
        return NULL;
    }
    uint8_t header[44];
    wav_header(header, 0);
    if (fwrite(header, 1, sizeof(header), rec->file) != sizeof(header)) {
        fclose(rec->file);
        remove(rec->temp);
        fail(err, errlen, "cannot write WAV header");
        free(rec);
        return NULL;
    }
    return rec;
}

int mos_wavrec_write(mos_wavrec_t* rec, const int16_t* pcm, size_t samples) {
    if (rec == NULL || rec->file == NULL || rec->failed) {
        return MOS_WAVREC_ERR;
    }
    if (rec->full || rec->data_bytes >= rec->max_bytes) {
        rec->full = true;
        return MOS_WAVREC_FULL;
    }
    if (pcm == NULL) {
        return MOS_WAVREC_ERR;
    }
    uint64_t room = rec->max_bytes - rec->data_bytes;
    size_t can = (size_t)(room / 2u);
    if (can == 0) {
        rec->full = true;
        return MOS_WAVREC_FULL;
    }
    const bool capped = samples > can;
    const size_t use = capped ? can : samples;
    if (use == 0) {
        return MOS_WAVREC_OK;
    }
    /* Level of the last accepted block (peak absolute amplitude). */
    uint32_t peak = 0;
    for (size_t i = 0; i < use; ++i) {
        const int32_t v = pcm[i];
        const uint32_t a = (uint32_t)(v < 0 ? -v : v);
        if (a > peak) {
            peak = a;
        }
    }
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    /* The board and host test are little-endian; keep a safe fallback. */
    uint8_t* swap = malloc(use * 2u);
    if (swap == NULL) {
        return MOS_WAVREC_ERR;
    }
    for (size_t i = 0; i < use; ++i) {
        swap[2 * i] = (uint8_t)((uint16_t)pcm[i] & 0xffu);
        swap[2 * i + 1] = (uint8_t)(((uint16_t)pcm[i] >> 8) & 0xffu);
    }
    const size_t wrote = fwrite(swap, sizeof(int16_t), use, rec->file);
    free(swap);
#else
    const size_t wrote = fwrite(pcm, sizeof(int16_t), use, rec->file);
#endif
    const size_t whole = wrote;
    rec->peak = peak;
    rec->data_bytes += (uint64_t)whole * 2u;
    if (whole < use) {
        rec->failed = true;
        rec->full = true;
        return MOS_WAVREC_ERR;
    }
    if (capped || rec->data_bytes >= rec->max_bytes) {
        rec->full = true;
    }
    return MOS_WAVREC_OK;
}

uint32_t mos_wavrec_elapsed_ms(const mos_wavrec_t* rec) {
    if (rec == NULL) {
        return 0;
    }
    return (uint32_t)(rec->data_bytes / MOS_WAVREC_BYTES_PER_MS);
}

uint32_t mos_wavrec_peak(const mos_wavrec_t* rec) {
    return rec != NULL ? rec->peak : 0;
}

bool mos_wavrec_full(const mos_wavrec_t* rec) {
    return rec != NULL && rec->full;
}

int mos_wavrec_finish(mos_wavrec_t* rec, char* err, size_t errlen) {
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    if (rec == NULL) {
        fail(err, errlen, "no recording");
        return MOS_WAVREC_ERR;
    }
    bool ok = true;
    char why[32] = "cannot finalize WAV";
    if (rec->file != NULL) {
        uint8_t header[44];
        wav_header(header, (uint32_t)rec->data_bytes);
        if (fseek(rec->file, 0, SEEK_SET) != 0 ||
            fwrite(header, 1, sizeof(header), rec->file) != sizeof(header) ||
            fflush(rec->file) != 0 || ferror(rec->file)) {
            ok = false;
            snprintf(why, sizeof(why), "cannot finalize WAV");
        }
        if (fclose(rec->file) != 0) {
            ok = false;
            snprintf(why, sizeof(why), "cannot close WAV");
        }
        rec->file = NULL;
    }
    if (ok && rename(rec->temp, rec->path) != 0) {
        ok = false;
        snprintf(why, sizeof(why), "cannot publish WAV");
    }
    if (!ok) {
        fail(err, errlen, why);
    }
    free(rec);
    return ok ? MOS_WAVREC_OK : MOS_WAVREC_ERR;
}

void mos_wavrec_abort(mos_wavrec_t* rec) {
    if (rec == NULL) {
        return;
    }
    if (rec->file != NULL) {
        fclose(rec->file);
        rec->file = NULL;
    }
    remove(rec->temp);
    free(rec);
}
