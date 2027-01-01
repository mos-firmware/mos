#define _POSIX_C_SOURCE 200809L
/* Production WAV writer + decoder test (P1-04).
 *
 * Compiles the real mos_audio_wavrec.c and mos_audio_wav.c and exercises the
 * canonical 16 kHz mono 16-bit format: transactional temp publish, canonical
 * header bytes, bounded maximum duration, existing-destination protection,
 * malformed/unsupported rejection with bounded text, streaming reads, seek,
 * duration/position and EOF. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mos_audio.h"
#include "mos_audio_wav.h"
#include "mos_audio_wavrec.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static uint32_t u32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t u16(const unsigned char* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static long file_size_of(const char* path) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) return -1;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fclose(f);
    return n;
}

static bool read_file(const char* path, unsigned char* out, size_t cap, size_t* got) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) return false;
    const size_t n = fread(out, 1, cap, f);
    fclose(f);
    if (got != NULL) *got = n;
    return true;
}

static bool write_file(const char* path, const void* data, size_t bytes) {
    FILE* f = fopen(path, "wb");
    if (f == NULL) return false;
    const bool ok = fwrite(data, 1, bytes, f) == bytes;
    fclose(f);
    return ok;
}

int main(void) {
    char dir[] = ".build/wavrec.XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char final_a[512], temp_a[512], final_b[512], final_c[512], bad[512], dst[512];
    snprintf(final_a, sizeof(final_a), "%s/note.wav", dir);
    snprintf(final_b, sizeof(final_b), "%s/existing.wav", dir);
    snprintf(final_c, sizeof(final_c), "%s/capped.wav", dir);
    snprintf(dst, sizeof(dst), "%s/out.wav", dir);
    snprintf(bad, sizeof(bad), "%s/bad.wav", dir);
    char err[96];

    /* --- temp path name + transactional publish ------------------------- */
    CHECK(mos_wavrec_temp_path(final_a, temp_a, sizeof(temp_a)));
    char want_temp[512];
    snprintf(want_temp, sizeof(want_temp), "%s/.note.wav.part", dir);
    CHECK(strcmp(temp_a, want_temp) == 0);
    CHECK(!mos_wavrec_temp_path(final_a, temp_a, 8));
    CHECK(!mos_wavrec_temp_path("/x/.hidden", temp_a, sizeof(temp_a)));

    int16_t pcm[1600];
    for (int i = 0; i < 1600; ++i) pcm[i] = (int16_t)((i % 200) - 100) * 100;
    mos_wavrec_t* rec = mos_wavrec_open(final_a, MOS_WAVREC_MAX_BYTES, err, sizeof(err));
    CHECK(rec != NULL);
    CHECK(access(final_a, 0) != 0); /* destination not created yet */
    CHECK(access(want_temp, 0) == 0); /* sibling temp exists */
    CHECK(mos_wavrec_write(rec, pcm, 1600) == MOS_WAVREC_OK);
    CHECK(!mos_wavrec_full(rec));
    CHECK(mos_wavrec_elapsed_ms(rec) == 100);
    CHECK(mos_wavrec_peak(rec) == 10000);
    CHECK(access(final_a, 0) != 0); /* still only temp before finish */
    CHECK(mos_wavrec_finish(rec, err, sizeof(err)) == MOS_WAVREC_OK);
    CHECK(access(want_temp, 0) != 0); /* temp moved, not copied */
    CHECK(file_size_of(final_a) == 44 + 3200);

    unsigned char bytes[44 + 3200];
    size_t got = 0;
    CHECK(read_file(final_a, bytes, sizeof(bytes), &got));
    CHECK(got == sizeof(bytes));
    CHECK(memcmp(bytes, "RIFF", 4) == 0);
    CHECK(u32(bytes + 4) == 36u + 3200u);
    CHECK(memcmp(bytes + 8, "WAVE", 4) == 0 && memcmp(bytes + 12, "fmt ", 4) == 0);
    CHECK(u32(bytes + 16) == 16u && u16(bytes + 20) == 1 && u16(bytes + 22) == 1);
    CHECK(u32(bytes + 24) == 16000u && u32(bytes + 28) == 32000u);
    CHECK(u16(bytes + 32) == 2 && u16(bytes + 34) == 16);
    CHECK(memcmp(bytes + 36, "data", 4) == 0 && u32(bytes + 40) == 3200u);
    CHECK(memcmp(bytes + 44, pcm, sizeof(pcm)) == 0);

    /* --- existing destination / partial is never overwritten ----------- */
    CHECK(write_file(final_b, "keep me", 7));
    CHECK(mos_wavrec_open(final_b, 1000, err, sizeof(err)) == NULL);
    CHECK(strcmp(err, "destination exists") == 0);
    CHECK(read_file(final_b, bytes, sizeof(bytes), &got) && got == 7 && memcmp(bytes, "keep me", 7) == 0);
    char part_only[512], part_b[512];
    snprintf(part_only, sizeof(part_only), "%s/partial.wav", dir);
    snprintf(part_b, sizeof(part_b), "%s/.partial.wav.part", dir);
    CHECK(write_file(part_b, "old partial", 11));
    CHECK(mos_wavrec_open(part_only, 1000, err, sizeof(err)) == NULL);
    CHECK(strcmp(err, "partial recording exists") == 0);
    CHECK(unlink(part_b) == 0);

    /* --- bounded maximum: partial block, full flag, valid final --------- */
    rec = mos_wavrec_open(final_c, 100, err, sizeof(err));
    CHECK(rec != NULL);
    CHECK(mos_wavrec_write(rec, pcm, 80) == MOS_WAVREC_OK); /* capped to 50 samples */
    CHECK(mos_wavrec_full(rec));
    CHECK(mos_wavrec_elapsed_ms(rec) == 3);
    CHECK(mos_wavrec_write(rec, pcm, 1) == MOS_WAVREC_FULL);
    CHECK(mos_wavrec_finish(rec, err, sizeof(err)) == MOS_WAVREC_OK);
    CHECK(file_size_of(final_c) == 44 + 100);
    CHECK(read_file(final_c, bytes, sizeof(bytes), &got));
    CHECK(got == 144 && u32(bytes + 40) == 100u);

    /* --- abort removes the temp and never publishes --------------------- */
    rec = mos_wavrec_open(dst, 1000, err, sizeof(err));
    CHECK(rec != NULL);
    CHECK(mos_wavrec_write(rec, pcm, 10) == MOS_WAVREC_OK);
    mos_wavrec_abort(rec);
    CHECK(access(dst, 0) != 0);
    char part_dst[512];
    snprintf(part_dst, sizeof(part_dst), "%s/.out.wav.part", dir);
    CHECK(access(part_dst, 0) != 0);

    /* --- decoder: open/info/stream/seek/EOF ----------------------------- */
    char derr[MOS_WAV_ERROR_BYTES];
    mos_wav_t* wav = mos_wav_open(final_a, derr, sizeof(derr));
    CHECK(wav != NULL);
    mos_wav_info_t info;
    CHECK(mos_wav_get_info(wav, &info) == MOS_AUDIO_OK);
    CHECK(info.sample_rate == 16000 && info.channels == 1 && info.bits == 16);
    CHECK(info.duration_ms == 100 && info.start_offset == 44);
    CHECK(info.file_size == 44 + 3200);
    CHECK(mos_wav_position_ms(wav) == 0 && mos_wav_byte_offset(wav) == 44);
    CHECK(mos_wav_set_output_rate(wav, 16000) == MOS_AUDIO_OK);
    CHECK(mos_wav_set_output_rate(wav, 44100) == MOS_AUDIO_EUNSUPPORTED);
    int16_t out[1600];
    CHECK(mos_wav_next(wav, out, 400) == 400);
    CHECK(memcmp(out, pcm, 400 * sizeof(int16_t)) == 0);
    CHECK(mos_wav_position_ms(wav) == 25);
    CHECK(mos_wav_seek_ms(wav, 50) == MOS_AUDIO_OK);
    CHECK(mos_wav_position_ms(wav) == 50);
    CHECK(mos_wav_byte_offset(wav) == 44 + 1600);
    CHECK(mos_wav_next(wav, out, 1600) == 800);
    CHECK(mos_wav_at_end(wav));
    CHECK(mos_wav_next(wav, out, 10) == 0);
    CHECK(mos_wav_seek_ms(wav, 9999) == MOS_AUDIO_OK);
    CHECK(mos_wav_position_ms(wav) == 100 && mos_wav_next(wav, out, 10) == 0);
    mos_wav_close(wav);

    /* --- decoder rejects malformed/unsupported files -------------------- */
    CHECK(mos_wav_open(final_b, derr, sizeof(derr)) == NULL);
    CHECK(strcmp(derr, "bad WAV header") == 0);
    CHECK(write_file(bad, "short", 5));
    CHECK(mos_wav_open(bad, derr, sizeof(derr)) == NULL);
    CHECK(strcmp(derr, "bad WAV header") == 0);
    /* Wrong sample rate (canonical header at offset 24). */
    CHECK(read_file(final_a, bytes, sizeof(bytes), &got));
    unsigned char patched[44];
    memcpy(patched, bytes, 44);
    patched[24] = 0x40; patched[25] = 0x1f; patched[26] = 0; patched[27] = 0; /* 8000 */
    CHECK(write_file(bad, patched, 44));
    CHECK(mos_wav_open(bad, derr, sizeof(derr)) == NULL);
    CHECK(strcmp(derr, "unsupported WAV format") == 0);
    /* Stereo. */
    memcpy(patched, bytes, 44);
    patched[22] = 2;
    CHECK(write_file(bad, patched, 44));
    CHECK(mos_wav_open(bad, derr, sizeof(derr)) == NULL);
    CHECK(strcmp(derr, "unsupported WAV format") == 0);
    /* 8-bit. */
    memcpy(patched, bytes, 44);
    patched[34] = 8;
    CHECK(write_file(bad, patched, 44));
    CHECK(mos_wav_open(bad, derr, sizeof(derr)) == NULL);
    CHECK(strcmp(derr, "unsupported WAV format") == 0);
    /* Float/compressed format tag. */
    memcpy(patched, bytes, 44);
    patched[20] = 3;
    CHECK(write_file(bad, patched, 44));
    CHECK(mos_wav_open(bad, derr, sizeof(derr)) == NULL);
    CHECK(strcmp(derr, "unsupported WAV format") == 0);
    CHECK(mos_wav_open(".build/definitely-missing.wav", derr, sizeof(derr)) == NULL);
    CHECK(strcmp(derr, "cannot open WAV") == 0);

    /* --- decoder tolerates an extra odd-sized chunk before data --------- */
    {
        const char* path = bad;
        unsigned char custom[256];
        size_t n = 0;
        memcpy(custom + n, "RIFF", 4); n += 4;
        n += 4; /* RIFF size filled after the body is built */
        const uint32_t data_bytes = 64;
        memcpy(custom + n, "WAVE", 4); n += 4;
        memcpy(custom + n, "fmt ", 4); n += 4;
        const unsigned char fmtsz[4] = {16, 0, 0, 0};
        memcpy(custom + n, fmtsz, 4); n += 4;
        const unsigned char fmt[16] = {1, 0, 1, 0, 0x80, 0x3e, 0, 0, 0x00, 0x7d, 0, 0, 2, 0, 16, 0};
        memcpy(custom + n, fmt, 16); n += 16;
        memcpy(custom + n, "LIST", 4); n += 4;
        const unsigned char list[4] = {3, 0, 0, 0};
        memcpy(custom + n, list, 4); n += 4;
        memcpy(custom + n, "abc", 3); n += 3;
        custom[n++] = 0; /* odd-size pad */
        memcpy(custom + n, "data", 4); n += 4;
        custom[n++] = data_bytes; custom[n++] = 0; custom[n++] = 0; custom[n++] = 0;
        for (uint32_t i = 0; i < data_bytes; ++i) custom[n++] = (unsigned char)i;
        const uint32_t riff_size = (uint32_t)(n - 8);
        custom[4] = (unsigned char)riff_size; custom[5] = (unsigned char)(riff_size >> 8);
        custom[6] = (unsigned char)(riff_size >> 16); custom[7] = (unsigned char)(riff_size >> 24);
        CHECK(write_file(path, custom, n));
        wav = mos_wav_open(path, derr, sizeof(derr));
        CHECK(wav != NULL);
        CHECK(mos_wav_get_info(wav, &info) == MOS_AUDIO_OK);
        CHECK(info.duration_ms == 2 && info.start_offset == n - data_bytes);
        CHECK(mos_wav_next(wav, out, 100) == 32);
        mos_wav_close(wav);
    }

    /* cleanup (best effort) */
    unlink(final_a); unlink(final_b); unlink(final_c); unlink(bad); rmdir(dir);
    printf("audio wav/wavrec: %u checks PASS\n", checks);
    return 0;
}
