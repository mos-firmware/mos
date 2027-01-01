/* Production backend seam test (P1-03a): generation acknowledgement and real
 * minimp3 open/header results. Proves accepted requests stay STARTING until
 * decoder open_ok, missing/corrupt files surface ERROR text, and stale
 * completion after replacement/stop is rejected. */
#include "mos_audio_backend.h"
#include "mos_audio.h"
#include "mos_audio_mp3.h"

#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int open_with_backend(mos_audio_backend_t* b, uint32_t gen, const char* path) {
    mos_mp3_t* m = mos_mp3_open(path);
    if (m == NULL) {
        (void)mos_audio_backend_fail(b, gen, "cannot open MP3");
        return -1;
    }
    mos_mp3_info_t info;
    if (mos_mp3_get_info(m, &info) != MOS_AUDIO_OK) {
        mos_mp3_close(m);
        (void)mos_audio_backend_fail(b, gen, "cannot read MP3 header");
        return -2;
    }
    mos_mp3_close(m);
    return 0;
}

int main(void) {
    mos_audio_backend_t b;
    mos_audio_backend_init(&b);
    CHECK(!mos_audio_backend_starting(&b) && !mos_audio_backend_error(&b));
    CHECK(!mos_audio_backend_current(&b, 1));

    /* Valid MP3: accepted request is STARTING until the real open/header acks. */
    mos_audio_backend_begin(&b, 1);
    CHECK(mos_audio_backend_starting(&b) && !mos_audio_backend_error(&b));
    CHECK(mos_audio_backend_current(&b, 1));
    CHECK(!mos_audio_backend_open_ok(&b, 9)); /* wrong generation rejected */
    CHECK(mos_audio_backend_starting(&b));
    CHECK(open_with_backend(&b, 1, "fixtures/tone16k.mp3") == 0);
    CHECK(mos_audio_backend_open_ok(&b, 1));
    CHECK(!mos_audio_backend_starting(&b) && !mos_audio_backend_error(&b));
    CHECK(mos_audio_backend_error_text(&b)[0] == '\0');

    /* Missing file: surfaces ERROR text and keeps session metadata in caller. */
    mos_audio_backend_begin(&b, 2);
    CHECK(open_with_backend(&b, 2, "fixtures/does-not-exist.mp3") == -1);
    CHECK(mos_audio_backend_error(&b) && !mos_audio_backend_starting(&b));
    CHECK(strcmp(mos_audio_backend_error_text(&b), "cannot open MP3") == 0);
    CHECK(!mos_audio_backend_open_ok(&b, 2));
    CHECK(!mos_audio_backend_eof(&b, 2));
    CHECK(mos_audio_backend_error(&b));

    /* Corrupt file: real minimp3 rejects; ERROR is retained until new begin. */
    FILE* f = fopen(".build/corrupt.mp3", "wb");
    CHECK(f != NULL);
    fputs("this is not an mp3 frame", f);
    fclose(f);
    mos_audio_backend_begin(&b, 3);
    CHECK(!mos_audio_backend_error(&b) && mos_audio_backend_starting(&b));
    CHECK(open_with_backend(&b, 3, ".build/corrupt.mp3") != 0);
    CHECK(mos_audio_backend_error(&b));
    CHECK(strlen(mos_audio_backend_error_text(&b)) > 0);

    /* Replacement/stop invalidates in-flight open results (stale rejected). */
    mos_audio_backend_begin(&b, 10);
    mos_audio_backend_begin(&b, 11);
    CHECK(!mos_audio_backend_current(&b, 10));
    CHECK(!mos_audio_backend_open_ok(&b, 10));
    CHECK(!mos_audio_backend_fail(&b, 10, "cannot open MP3"));
    CHECK(!mos_audio_backend_eof(&b, 10));
    CHECK(mos_audio_backend_current(&b, 11) && mos_audio_backend_starting(&b));
    CHECK(mos_audio_backend_open_ok(&b, 11));
    CHECK(!mos_audio_backend_starting(&b));
    mos_audio_backend_stop(&b);
    CHECK(!mos_audio_backend_current(&b, 11));
    CHECK(!mos_audio_backend_open_ok(&b, 11));
    CHECK(!mos_audio_backend_fail(&b, 11, "cannot open MP3"));
    CHECK(!mos_audio_backend_eof(&b, 11));
    CHECK(!mos_audio_backend_starting(&b) && !mos_audio_backend_error(&b));

    /* EOF accepted only for the current acknowledged generation. */
    mos_audio_backend_begin(&b, 12);
    CHECK(mos_audio_backend_open_ok(&b, 12));
    CHECK(mos_audio_backend_eof(&b, 12));
    CHECK(!mos_audio_backend_eof(&b, 12));
    CHECK(!mos_audio_backend_current(&b, 12));

    printf("audio backend seam: %u checks PASS\n", checks);
    return 0;
}
