#pragma once
/* Production backend generation/observation seam for services/audio (P1-03a).
 *
 * The service's requested session generation is acknowledged only by the real
 * decoder open result. Results carry the generation they were produced for;
 * stale open/error/EOF completions after replacement/stop are rejected. The
 * observed state exposes STARTING / ERROR (with owned text) separately from
 * the desired policy model state. Pure C; shared by firmware and host tests. */
#include <stdbool.h>
#include <stdint.h>
#define MOS_AUDIO_BACKEND_ERROR_BYTES 64

typedef struct {
    bool active;
    bool ready;
    bool failed;
    uint32_t request_gen;
    char error[MOS_AUDIO_BACKEND_ERROR_BYTES];
} mos_audio_backend_t;

void mos_audio_backend_init(mos_audio_backend_t* backend);
void mos_audio_backend_begin(mos_audio_backend_t* backend, uint32_t gen);
bool mos_audio_backend_current(const mos_audio_backend_t* backend, uint32_t gen);
bool mos_audio_backend_open_ok(mos_audio_backend_t* backend, uint32_t gen);
bool mos_audio_backend_fail(mos_audio_backend_t* backend, uint32_t gen, const char* text);
bool mos_audio_backend_fail_current(mos_audio_backend_t* backend, const char* text);
bool mos_audio_backend_eof(mos_audio_backend_t* backend, uint32_t gen);
void mos_audio_backend_stop(mos_audio_backend_t* backend);
bool mos_audio_backend_starting(const mos_audio_backend_t* backend);
bool mos_audio_backend_error(const mos_audio_backend_t* backend);
const char* mos_audio_backend_error_text(const mos_audio_backend_t* backend);
