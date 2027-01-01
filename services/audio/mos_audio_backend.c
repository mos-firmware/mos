#include "mos_audio_backend.h"
#include <stdio.h>
#include <string.h>

static void copy_error(mos_audio_backend_t* backend, const char* text) {
    snprintf(backend->error, sizeof(backend->error), "%s", text != NULL ? text : "");
}

void mos_audio_backend_init(mos_audio_backend_t* backend) {
    if (backend != NULL) {
        memset(backend, 0, sizeof(*backend));
    }
}

void mos_audio_backend_begin(mos_audio_backend_t* backend, uint32_t gen) {
    if (backend == NULL) return;
    backend->active = true;
    backend->ready = false;
    backend->failed = false;
    backend->request_gen = gen;
    backend->error[0] = '\0';
}

bool mos_audio_backend_current(const mos_audio_backend_t* backend, uint32_t gen) {
    return backend != NULL && backend->active && backend->request_gen == gen;
}

bool mos_audio_backend_open_ok(mos_audio_backend_t* backend, uint32_t gen) {
    if (!mos_audio_backend_current(backend, gen) || backend->failed) return false;
    backend->ready = true;
    backend->failed = false;
    backend->error[0] = '\0';
    return true;
}

bool mos_audio_backend_fail(mos_audio_backend_t* backend, uint32_t gen, const char* text) {
    if (!mos_audio_backend_current(backend, gen)) return false;
    backend->ready = false;
    backend->failed = true;
    copy_error(backend, text);
    return true;
}

bool mos_audio_backend_fail_current(mos_audio_backend_t* backend, const char* text) {
    if (backend == NULL || !backend->active) return false;
    backend->ready = false;
    backend->failed = true;
    copy_error(backend, text);
    return true;
}

bool mos_audio_backend_eof(mos_audio_backend_t* backend, uint32_t gen) {
    if (!mos_audio_backend_current(backend, gen) || backend->failed) return false;
    backend->active = false;
    backend->ready = false;
    backend->failed = false;
    backend->error[0] = '\0';
    return true;
}

void mos_audio_backend_stop(mos_audio_backend_t* backend) {
    if (backend != NULL) {
        memset(backend, 0, sizeof(*backend));
    }
}

bool mos_audio_backend_starting(const mos_audio_backend_t* backend) {
    return backend != NULL && backend->active && !backend->ready && !backend->failed;
}

bool mos_audio_backend_error(const mos_audio_backend_t* backend) {
    return backend != NULL && backend->active && backend->failed;
}

const char* mos_audio_backend_error_text(const mos_audio_backend_t* backend) {
    return backend != NULL ? backend->error : "";
}
