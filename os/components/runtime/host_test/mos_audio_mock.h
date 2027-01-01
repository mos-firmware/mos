#pragma once
/* Scriptable stand-in for services/audio, used by the runtime host
 * tests. It implements the legacy and session service calls the ABI wrappers
 * make and keeps a small state machine so tests can exercise real
 * transitions (backed by the shared pure session policy model).
 *
 * Not part of the firmware build.
 *
 * The service enum uses the chip's mode numbers (MOS_AUDIO_CHIP_ROUTE_*); the
 * app API uses MOS_AUDIO_ROUTE_* (0/1). Both may be included in one file.
 */
#include <stdbool.h>
#include <stdint.h>

#include "mos_audio.h"
#include "mos_audio_microphone.h"
#include "mos_audio_session.h"

typedef struct {
    /* Scripted results for the next call (MOS_AUDIO_OK by default). */
    int play_rc;
    int control_rc; /* pause/resume/stop/seek/volume/route/set_loop/session actions */

    /* What the wrappers did. */
    int calls;
    int plays;
    int session_plays;
    int restores;
    int nexts;
    int prevs;
    int queue_sets;
    int queue_starts;
    char last_path[512];
    char last_title[MOS_AUDIO_SESSION_TITLE_MAX + 1];
    int last_source;
    int last_route;
    int last_volume;
    uint32_t last_seek;
    bool loop_on;
    uint32_t loop_start_ms;

    /* State reported by mos_audio_status(). */
    mos_audio_status_t status;

    /* Owned audio queue mock (P1-03c). queue_ready is the capability source:
     * set false to simulate an old/P1-03a host with no queue support. */
    bool queue_ready;
    /* Microphone capture mock (P1-04). */
    bool capture_ready;   /* capability source; set false for a missing service */
    int mic_calls;
    int mic_start_rc;     /* scripted service results */
    int mic_pause_rc;
    int mic_stop_rc;
    bool mic_active;
    int mic_state;        /* mos_microphone_state_t */
    uint32_t mic_elapsed_ms;
    uint32_t mic_level;
    uint32_t mic_flags;
    char mic_path[MOS_MICROPHONE_PATH_MAX + 1];
    char mic_error[MOS_MICROPHONE_ERROR_MAX + 1];
    char mic_owner[48];
    int mic_release_stops;
    int mic_suspend_stops;
} mos_audio_mock_t;

extern mos_audio_mock_t mos_audio_mock;

void mos_audio_mock_reset(void);

/* Test helper: simulate the native call/ring/recording arbitration hooks.
 * reason is one MOS_AUDIO_INTERRUPT_* value; returns MOS_AUDIO_*. */
int mos_audio_mock_interrupt(uint32_t reason, bool begin);

/* Test helpers: acknowledge/fail the real decoder completion for the current
 * generation (the mock stays observed STARTING until ack/fail). */
int mos_audio_mock_decoder_ack(void);
int mos_audio_mock_decoder_fail(const char* text);
/* Test helper: complete the current entry at EOF. Advances to the next owned
 * queue entry (observed STARTING) or ends the session as the service does. */
int mos_audio_mock_eof(void);
