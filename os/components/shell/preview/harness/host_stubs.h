/*
 * Host-only test hooks implemented by host_stubs.c. The shell never includes
 * this header; the preview's stage tests use it to seed service state and
 * observe which native hooks an LVGL control actually invoked.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Fake service-owned audio session (P1-03a contract). */
void host_audio_session_reset(void);
void host_audio_session_set_snapshot(uint32_t source, uint32_t state, const char* title,
                                     uint32_t position_ms, uint32_t duration_ms,
                                     uint32_t interruptions, uint32_t flags, const char* error);
void host_audio_session_set_unavailable(bool unavailable);
void host_audio_session_set_control_rc(int rc);
void host_audio_session_set_user_paused(bool paused);
void host_audio_session_set_queue_supported(bool supported);
void host_audio_session_set_queue(uint32_t count, uint32_t index);

int host_audio_session_get_calls(void);
int host_audio_session_pause_calls(void);
int host_audio_session_resume_calls(void);
int host_audio_session_stop_calls(void);
int host_audio_session_seek_calls(void);
uint32_t host_audio_session_last_seek(void);
int host_audio_session_call_begin_calls(void);
int host_audio_session_call_end_calls(void);
int host_audio_session_ring_begin_calls(void);
int host_audio_session_ring_end_calls(void);
int host_audio_session_interrupt_begin_calls(void);
int host_audio_session_interrupt_end_calls(void);
int host_audio_session_auto_resume_calls(void);
int host_audio_session_interrupt_mask(void);
int host_session_state(void);
int host_audio_session_flags(void);
uint32_t host_audio_session_position(void);
int host_legacy_audio_pause_calls(void);
int host_legacy_audio_resume_calls(void);
int host_audio_session_next_calls(void);
int host_audio_session_prev_calls(void);
int host_audio_queue_index(void);

/* Number of PARTIAL/FAST refresh requests the shell has made. */
int host_refresh_count(void);

/* QR result action test hooks. */
int host_intents_submit_call_count(void);
const mos_intent_t* host_intents_last_submitted(void);
void host_intents_reset_mock(void);
void host_intents_set_submit_rc(mos_result_t rc);

#ifdef __cplusplus
}
#endif
