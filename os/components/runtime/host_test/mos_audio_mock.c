/* Mock audio service for the runtime host tests (see mos_audio_mock.h). */
#include <stdio.h>
#include <string.h>

#include "mos_audio_mock.h"
#include "../../../../services/audio/mos_audio_session_model.c"

mos_audio_mock_t mos_audio_mock;
static mos_session_model_t g_session;
static bool g_obs_ready;
static bool g_obs_failed;
static char g_obs_error[64];

static int session_result(int rc) {
    switch (rc) {
        case MOS_SESSION_OK:
            return MOS_AUDIO_OK;
        case MOS_SESSION_BUSY:
            return MOS_AUDIO_EBUSY;
        case MOS_SESSION_UNSUPPORTED:
            return MOS_AUDIO_EUNSUPPORTED;
        case MOS_SESSION_INVALID:
        default:
            return MOS_AUDIO_EINVAL;
    }
}

/* A newly accepted track starts observed STARTING until ack/fail. */
static void mock_obs_begin(void) {
    g_obs_ready = false;
    g_obs_failed = false;
    g_obs_error[0] = '\0';
    mos_audio_mock.status.playing = true;
    mos_audio_mock.status.paused = false;
    mos_audio_mock.status.ended = false;
    mos_audio_mock.status.position_ms = 0;
    mos_audio_mock.status.duration_ms = 0;
    mos_audio_mock.status.error[0] = '\0';
}

static void derive_title(const char* path, char* out, size_t cap) {
    const char* base = path != NULL ? path : "";
    const char* slash = strrchr(base, '/');
    if (slash != NULL) {
        base = slash + 1;
    }
    size_t n = 0;
    while (base[n] != '\0' && n + 1 < cap) {
        ++n;
    }
    memcpy(out, base, n);
    out[n] = '\0';
}

void mos_audio_mock_reset(void) {
    memset(&mos_audio_mock, 0, sizeof(mos_audio_mock));
    mos_audio_mock.status.route = MOS_AUDIO_CHIP_ROUTE_LOCAL; /* chip mode 1 */
    mos_audio_mock.status.volume = 70;
    mos_audio_mock.status.ready = true;
    mos_audio_mock.queue_ready = true;
    mos_audio_mock.capture_ready = true;
    mos_audio_mock.mic_state = MOS_MICROPHONE_IDLE;
    mos_session_model_init(&g_session, (uint32_t)MOS_AUDIO_CHIP_ROUTE_LOCAL, 70);
    g_obs_ready = false;
    g_obs_failed = false;
    g_obs_error[0] = '\0';
}

int mos_audio_mock_decoder_ack(void) {
    if (g_session.active.source == MOS_SESSION_NONE) return MOS_AUDIO_EINVAL;
    g_obs_ready = true;
    g_obs_failed = false;
    g_obs_error[0] = '\0';
    if (++g_session.revision == 0) ++g_session.revision;
    return MOS_AUDIO_OK;
}

int mos_audio_mock_decoder_fail(const char* text) {
    if (g_session.active.source == MOS_SESSION_NONE) return MOS_AUDIO_EINVAL;
    g_obs_ready = false;
    g_obs_failed = true;
    if (++g_session.revision == 0) ++g_session.revision;
    snprintf(g_obs_error, sizeof(g_obs_error), "%s", text != NULL ? text : "");
    snprintf(mos_audio_mock.status.error, sizeof(mos_audio_mock.status.error), "%s",
             text != NULL ? text : "");
    return MOS_AUDIO_OK;
}

static int mock_start_session(mos_audio_source_t source, const char* path,
                              const char* title, bool legacy) {
    char derived[MOS_AUDIO_SESSION_TITLE_MAX + 1];
    const char* effective_title = title;
    if (effective_title == NULL || effective_title[0] == '\0') {
        derive_title(path, derived, sizeof(derived));
        effective_title = derived;
    }
    int mrc = mos_session_model_start(&g_session, (mos_session_source_t)source, path,
                                      effective_title);
    if (mrc != MOS_SESSION_OK) {
        return session_result(mrc);
    }
    if (!legacy) {
        ++mos_audio_mock.session_plays;
    }
    g_obs_ready = false;
    g_obs_failed = false;
    g_obs_error[0] = '\0';
    mos_audio_mock.last_source = (int)source;
    snprintf(mos_audio_mock.last_title, sizeof(mos_audio_mock.last_title), "%s",
             effective_title);
    mos_audio_mock.status.playing = true;
    mos_audio_mock.status.paused = false;
    mos_audio_mock.status.ended = false;
    mos_audio_mock.status.position_ms = 0;
    mos_audio_mock.status.error[0] = '\0';
    return MOS_AUDIO_OK;
}

int mos_audio_play_file(const char* path) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.play_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.play_rc;
    }
    if (path == NULL) {
        return MOS_AUDIO_EINVAL;
    }
    ++mos_audio_mock.plays;
    snprintf(mos_audio_mock.last_path, sizeof(mos_audio_mock.last_path), "%s", path);
    return mock_start_session(MOS_AUDIO_SOURCE_MUSIC, path, NULL, true);
}

int mos_audio_session_play(mos_audio_source_t source, const char* path, const char* title) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.play_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.play_rc;
    }
    if (path == NULL) {
        return MOS_AUDIO_EINVAL;
    }
    ++mos_audio_mock.plays;
    snprintf(mos_audio_mock.last_path, sizeof(mos_audio_mock.last_path), "%s", path);
    const int rc = mock_start_session(source, path, title, false);
    if (rc == MOS_AUDIO_OK && source == MOS_AUDIO_SOURCE_VOICE) {
        /* Deterministic WAV rule parity: Voice accepts canonical ".wav" names
         * (and later acks to PLAYING); anything else is observed ERROR. */
        const size_t len = strlen(path);
        const bool wav = len >= 4 && strcmp(path + len - 4, ".wav") == 0;
        if (!wav || strstr(path, ".bad") != NULL) {
            g_obs_ready = false;
            g_obs_failed = true;
            snprintf(g_obs_error, sizeof(g_obs_error), "%s",
                     wav ? "bad WAV header" : "unsupported WAV format");
        }
    }
    return rc;
}

int mos_audio_session_pause(void) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    if (g_session.active.source == MOS_SESSION_NONE ||
        g_session.active.state == MOS_SESSION_IDLE) {
        return MOS_AUDIO_EINVAL;
    }
    if (g_obs_failed) {
        return MOS_AUDIO_EIO;
    }
    if (g_session.active.user_paused) {
        return MOS_AUDIO_EINVAL;
    }
    int mrc = mos_session_model_pause(&g_session);
    if (mrc == MOS_SESSION_OK) {
        mos_audio_mock.status.playing = true;
        mos_audio_mock.status.paused = true;
        mos_audio_mock.status.ended = false;
    }
    return session_result(mrc);
}

int mos_audio_pause(void) {
    return mos_audio_session_pause();
}

int mos_audio_session_resume(void) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    if (g_session.active.source == MOS_SESSION_NONE ||
        g_session.active.state == MOS_SESSION_IDLE) {
        return MOS_AUDIO_EINVAL;
    }
    if (g_obs_failed) {
        return MOS_AUDIO_EIO;
    }
    if (g_session.active.state == MOS_SESSION_PLAYING && !g_session.active.user_paused) {
        return MOS_AUDIO_EINVAL;
    }
    int mrc = mos_session_model_resume(&g_session);
    if (mrc == MOS_SESSION_OK) {
        mos_audio_mock.status.playing = true;
        mos_audio_mock.status.paused = false;
    }
    return session_result(mrc);
}

int mos_audio_resume(void) {
    return mos_audio_session_resume();
}

int mos_audio_session_stop(void) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    (void)mos_session_model_stop(&g_session);
    mos_audio_mock.status.playing = false;
    mos_audio_mock.status.paused = false;
    return MOS_AUDIO_OK;
}

int mos_audio_stop(void) {
    return mos_audio_session_stop();
}

int mos_audio_session_seek(uint32_t position_ms) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    if (g_session.active.source == MOS_SESSION_NONE ||
        g_session.active.state == MOS_SESSION_IDLE) {
        return MOS_AUDIO_EINVAL;
    }
    if (g_obs_failed) {
        return MOS_AUDIO_EIO;
    }
    if (g_session.interruptions) {
        return MOS_AUDIO_EBUSY;
    }
    mos_audio_mock.last_seek = position_ms;
    if (mos_audio_mock.status.duration_ms != 0 &&
        position_ms > mos_audio_mock.status.duration_ms) {
        position_ms = mos_audio_mock.status.duration_ms;
    }
    mos_audio_mock.status.position_ms = position_ms;
    (void)mos_session_model_position(&g_session, position_ms,
                                     mos_audio_mock.status.duration_ms, false);
    return MOS_AUDIO_OK;
}

int mos_audio_seek(uint32_t position_ms) {
    return mos_audio_session_seek(position_ms);
}

int mos_audio_volume(int percent) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    if (percent < 0 || percent > 100) {
        return MOS_AUDIO_EINVAL;
    }
    mos_audio_mock.last_volume = percent;
    mos_audio_mock.status.volume = percent;
    (void)mos_session_model_volume(&g_session, percent);
    return MOS_AUDIO_OK;
}

int mos_audio_route(mos_audio_chip_route_t route) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    if (route != MOS_AUDIO_CHIP_ROUTE_LOCAL && route != MOS_AUDIO_CHIP_ROUTE_BT &&
        route != MOS_AUDIO_CHIP_ROUTE_BT_RECEIVE) {
        return MOS_AUDIO_EINVAL;
    }
    if (g_session.interruptions) {
        return MOS_AUDIO_EBUSY;
    }
    if (route == MOS_AUDIO_CHIP_ROUTE_LOCAL || route == MOS_AUDIO_CHIP_ROUTE_BT) {
        int mrc = mos_session_model_route(&g_session, (uint32_t)route);
        if (mrc != MOS_SESSION_OK) {
            return session_result(mrc);
        }
    }
    mos_audio_mock.last_route = (int)route;
    mos_audio_mock.status.route = (int)route;
    return MOS_AUDIO_OK;
}

int mos_audio_set_loop(bool on, uint32_t loop_start_ms) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    mos_audio_mock.loop_on = on;
    mos_audio_mock.loop_start_ms = loop_start_ms;
    return MOS_AUDIO_OK;
}

int mos_audio_status(mos_audio_status_t* out) {
    ++mos_audio_mock.calls;
    if (out == NULL) {
        return MOS_AUDIO_EINVAL;
    }
    *out = mos_audio_mock.status;
    return MOS_AUDIO_OK;
}

int mos_audio_session_restore_music(void) {
    ++mos_audio_mock.calls;
    ++mos_audio_mock.restores;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    int mrc = mos_session_model_restore_music(&g_session);
    if (mrc == MOS_SESSION_OK) {
        g_obs_ready = false;
        g_obs_failed = false;
        g_obs_error[0] = '\0';
        mos_audio_mock.status.playing = true;
        mos_audio_mock.status.paused = g_session.active.state == MOS_SESSION_PAUSED;
        mos_audio_mock.status.ended = false;
        mos_audio_mock.status.position_ms = g_session.active.position_ms;
        mos_audio_mock.status.duration_ms = g_session.active.duration_ms;
        mos_audio_mock.status.error[0] = '\0';
    }
    return session_result(mrc);
}

int mos_audio_mock_eof(void) {
    if (g_session.active.source == MOS_SESSION_NONE) return MOS_AUDIO_EINVAL;
    if (mos_session_model_eof_advance(&g_session)) {
        mock_obs_begin();
        return MOS_AUDIO_OK;
    }
    (void)mos_session_model_position(&g_session, g_session.active.position_ms,
                                     g_session.active.duration_ms, true);
    g_obs_ready = true;
    g_obs_failed = false;
    mos_audio_mock.status.playing = false;
    mos_audio_mock.status.paused = false;
    mos_audio_mock.status.ended = true;
    return MOS_AUDIO_OK;
}

int mos_audio_session_next(void) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    const int mrc = mos_session_model_next(&g_session);
    if (mrc != MOS_SESSION_OK) {
        return session_result(mrc);
    }
    ++mos_audio_mock.nexts;
    snprintf(mos_audio_mock.last_path, sizeof(mos_audio_mock.last_path), "%s",
             g_session.active.path);
    snprintf(mos_audio_mock.last_title, sizeof(mos_audio_mock.last_title), "%s",
             g_session.active.title);
    mos_audio_mock.last_source = (int)g_session.active.source;
    mock_obs_begin();
    return MOS_AUDIO_OK;
}

int mos_audio_session_prev(void) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    const int mrc = mos_session_model_prev(&g_session);
    if (mrc != MOS_SESSION_OK) {
        return session_result(mrc);
    }
    ++mos_audio_mock.prevs;
    snprintf(mos_audio_mock.last_path, sizeof(mos_audio_mock.last_path), "%s",
             g_session.active.path);
    snprintf(mos_audio_mock.last_title, sizeof(mos_audio_mock.last_title), "%s",
             g_session.active.title);
    mos_audio_mock.last_source = (int)g_session.active.source;
    mock_obs_begin();
    return MOS_AUDIO_OK;
}

int mos_audio_session_queue_set(mos_audio_source_t source, const mos_audio_queue_t* queue,
                                uint32_t flags) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    if (source == MOS_AUDIO_SOURCE_VOICE) return MOS_AUDIO_EUNSUPPORTED;
    if ((source != MOS_AUDIO_SOURCE_MUSIC && source != MOS_AUDIO_SOURCE_BOOK) ||
        queue == NULL || flags != 0 || queue->count > MOS_AUDIO_QUEUE_MAX_ENTRIES ||
        (queue->count > 0 && queue->start_index >= queue->count)) {
        return MOS_AUDIO_EINVAL;
    }
    const uint32_t count = queue->count;
    char derived[MOS_AUDIO_QUEUE_TITLE_MAX + 1];
    for (uint32_t i = 0; i < count; ++i) {
        const char* title = queue->titles[i];
        if (title[0] == '\0') {
            derive_title(queue->paths[i], derived, sizeof(derived));
            title = derived;
        }
        if (queue->paths[i][0] == '\0' ||
            strlen(queue->paths[i]) >= MOS_AUDIO_QUEUE_PATH_MAX + 1 ||
            strlen(title) >= MOS_AUDIO_QUEUE_TITLE_MAX + 1) {
            return MOS_AUDIO_EINVAL;
        }
    }
    int mrc = mos_session_model_queue_reset(&g_session, (mos_session_source_t)source, count,
                                            queue->start_index);
    if (mrc != MOS_SESSION_OK) return session_result(mrc);
    for (uint32_t i = 0; i < count; ++i) {
        const char* title = queue->titles[i];
        if (title[0] == '\0') {
            derive_title(queue->paths[i], derived, sizeof(derived));
            title = derived;
        }
        mrc = mos_session_model_queue_put(&g_session, (mos_session_source_t)source, i,
                                          queue->paths[i], title);
        if (mrc != MOS_SESSION_OK) return session_result(mrc);
    }
    ++mos_audio_mock.queue_sets;
    return MOS_AUDIO_OK;
}

int mos_audio_session_queue_start(mos_audio_source_t source, uint32_t index) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    if (source == MOS_AUDIO_SOURCE_VOICE) return MOS_AUDIO_EUNSUPPORTED;
    if (source != MOS_AUDIO_SOURCE_MUSIC && source != MOS_AUDIO_SOURCE_BOOK) {
        return MOS_AUDIO_EINVAL;
    }
    const int mrc = mos_session_model_queue_play(&g_session, (mos_session_source_t)source,
                                                 index);
    if (mrc != MOS_SESSION_OK) return session_result(mrc);
    ++mos_audio_mock.queue_starts;
    snprintf(mos_audio_mock.last_path, sizeof(mos_audio_mock.last_path), "%s",
             g_session.active.path);
    snprintf(mos_audio_mock.last_title, sizeof(mos_audio_mock.last_title), "%s",
             g_session.active.title);
    mos_audio_mock.last_source = (int)source;
    mock_obs_begin();
    return MOS_AUDIO_OK;
}

mos_result_t mos_audio_session_queue_info(mos_audio_queue_info_t* out, uint32_t out_size) {
    ++mos_audio_mock.calls;
    if (out == NULL || out_size < (uint32_t)sizeof(mos_audio_queue_info_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_AUDIO_QUEUE_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_audio_queue_info_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    mos_audio_queue_info_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_AUDIO_QUEUE_VERSION;
    snap.source = (uint32_t)g_session.active.source;
    if (g_session.active.source == MOS_SESSION_MUSIC) {
        snap.count = g_session.music_queue.count;
        snap.index = g_session.music_queue.index;
    } else if (g_session.active.source == MOS_SESSION_BOOK) {
        snap.count = g_session.book_queue.count;
        snap.index = g_session.book_queue.index;
    }
    memcpy(out, &snap, sizeof(snap));
    return MOS_OK;
}

bool mos_audio_session_queue_ready(void) {
    return mos_audio_mock.queue_ready;
}

int mos_audio_mock_interrupt(uint32_t reason, bool begin) {
    int mrc = mos_session_model_interrupt(&g_session, reason, begin);
    if (mrc == MOS_SESSION_OK && g_session.active.source != MOS_SESSION_NONE) {
        if (g_session.active.state == MOS_SESSION_PAUSED) {
            mos_audio_mock.status.paused = true;
        } else if (g_session.active.state == MOS_SESSION_PLAYING) {
            mos_audio_mock.status.paused = false;
        }
    }
    return session_result(mrc);
}

int mos_audio_session_interrupt(uint32_t reason, bool begin) {
    ++mos_audio_mock.calls;
    if (mos_audio_mock.control_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.control_rc;
    }
    return mos_audio_mock_interrupt(reason, begin);
}

mos_result_t mos_audio_session_get(mos_audio_session_t* out, uint32_t out_size) {
    ++mos_audio_mock.calls;
    if (out == NULL || out_size < (uint32_t)sizeof(mos_audio_session_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_AUDIO_SESSION_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_audio_session_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    mos_audio_session_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_AUDIO_SESSION_VERSION;
    const mos_session_track_t* t = &g_session.active;
    snap.source = (uint32_t)t->source;
    if (t->source == MOS_SESSION_NONE) {
        snap.state = MOS_AUDIO_PLAYBACK_IDLE;
    } else if (g_obs_failed) {
        snap.state = MOS_AUDIO_PLAYBACK_ERROR;
        snprintf(snap.error, sizeof(snap.error), "%s", g_obs_error);
    } else if (!g_obs_ready) {
        snap.state = MOS_AUDIO_PLAYBACK_STARTING;
    } else {
        snap.state = (uint32_t)t->state;
    }
    snap.route = t->route == 2u ? (uint32_t)MOS_AUDIO_ROUTE_BT
                                : (uint32_t)MOS_AUDIO_ROUTE_LOCAL;
    snap.volume = t->volume;
    snap.position_ms = t->position_ms;
    snap.duration_ms = t->duration_ms;
    snap.interruptions = g_session.interruptions;
    snap.next_request = g_session.next_requests;
    snap.prev_request = g_session.prev_requests;
    snap.revision = g_session.revision;
    if (t->user_paused) {
        snap.flags |= MOS_AUDIO_SESSION_FLAG_USER_PAUSED;
    }
    if (g_session.music_available) {
        snap.flags |= MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED;
    }
    if (g_session.interruptions) {
        snap.flags |= MOS_AUDIO_SESSION_FLAG_INTERRUPTED;
    }
    if (t->source != MOS_SESSION_NONE && snap.state == MOS_AUDIO_PLAYBACK_IDLE &&
        t->state == MOS_SESSION_IDLE) {
        snap.flags |= MOS_AUDIO_SESSION_FLAG_ENDED;
    }
    memcpy(snap.title, t->title, sizeof(snap.title));
    memcpy(snap.path, t->path, sizeof(snap.path));
    memcpy(out, &snap, sizeof(snap));
    return MOS_OK;
}

bool mos_audio_session_ready(void) {
    return true;
}

/* --------------------------------------------------------------- capture */

bool mos_audio_capture_ready(void) {
    return mos_audio_mock.capture_ready;
}

int mos_audio_capture_start(const char* path, const char* owner, uint32_t flags) {
    ++mos_audio_mock.mic_calls;
    if (mos_audio_mock.mic_start_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.mic_start_rc;
    }
    if (path == NULL || path[0] == '\0' || flags != 0 || strlen(path) >= 512) {
        return MOS_AUDIO_EINVAL;
    }
    if (mos_audio_mock.mic_active ||
        (g_session.interruptions & (MOS_SESSION_CALL | MOS_SESSION_RING | MOS_SESSION_RECORD)) != 0) {
        return MOS_AUDIO_EBUSY;
    }
    const int mrc = mos_session_model_interrupt(&g_session, MOS_SESSION_RECORD, true);
    if (mrc != MOS_SESSION_OK) {
        return session_result(mrc);
    }
    if (g_session.active.source != MOS_SESSION_NONE &&
        g_session.active.state == MOS_SESSION_PAUSED) {
        mos_audio_mock.status.paused = true;
    }
    mos_audio_mock.mic_active = true;
    mos_audio_mock.mic_state = MOS_MICROPHONE_RECORDING;
    snprintf(mos_audio_mock.mic_path, sizeof(mos_audio_mock.mic_path), "%s", path);
    snprintf(mos_audio_mock.mic_owner, sizeof(mos_audio_mock.mic_owner), "%s",
             owner != NULL ? owner : "");
    mos_audio_mock.mic_elapsed_ms = 0;
    mos_audio_mock.mic_level = 0;
    mos_audio_mock.mic_flags = 0;
    mos_audio_mock.mic_error[0] = '\0';
    return MOS_AUDIO_OK;
}

int mos_audio_capture_pause(bool paused) {
    ++mos_audio_mock.mic_calls;
    if (mos_audio_mock.mic_pause_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.mic_pause_rc;
    }
    if (!mos_audio_mock.mic_active) {
        return MOS_AUDIO_EINVAL;
    }
    mos_audio_mock.mic_state = paused ? MOS_MICROPHONE_PAUSED : MOS_MICROPHONE_RECORDING;
    return MOS_AUDIO_OK;
}

int mos_audio_capture_stop(void) {
    ++mos_audio_mock.mic_calls;
    if (mos_audio_mock.mic_stop_rc != MOS_AUDIO_OK) {
        return mos_audio_mock.mic_stop_rc;
    }
    if (!mos_audio_mock.mic_active) {
        return MOS_AUDIO_OK;
    }
    mos_audio_mock.mic_active = false;
    mos_audio_mock.mic_state = MOS_MICROPHONE_FINISHED;
    mos_audio_mock.mic_level = 0;
    (void)mos_session_model_interrupt(&g_session, MOS_SESSION_RECORD, false);
    mos_audio_mock.status.paused =
        g_session.active.source != MOS_SESSION_NONE &&
        g_session.active.state == MOS_SESSION_PAUSED;
    return MOS_AUDIO_OK;
}

mos_result_t mos_audio_capture_info(mos_microphone_info_t* out, uint32_t out_size) {
    ++mos_audio_mock.mic_calls;
    if (out == NULL || out_size < (uint32_t)sizeof(mos_microphone_info_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_MICROPHONE_INFO_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_microphone_info_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    if (!mos_audio_mock.capture_ready) {
        return MOS_ERR_UNSUPPORTED;
    }
    mos_microphone_info_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_MICROPHONE_INFO_VERSION;
    snap.state = mos_audio_mock.mic_state;
    snap.flags = mos_audio_mock.mic_flags;
    snap.elapsed_ms = mos_audio_mock.mic_elapsed_ms;
    snap.max_ms = MOS_MICROPHONE_MAX_MS;
    snap.level = mos_audio_mock.mic_level;
    snprintf(snap.path, sizeof(snap.path), "%s", mos_audio_mock.mic_path);
    snprintf(snap.error, sizeof(snap.error), "%s", mos_audio_mock.mic_error);
    memcpy(out, &snap, sizeof(snap));
    return MOS_OK;
}

void mos_audio_capture_on_app_release(const char* app_id) {
    if (!mos_audio_mock.mic_active || app_id == NULL || app_id[0] == '\0' ||
        strcmp(mos_audio_mock.mic_owner, app_id) != 0) {
        return;
    }
    ++mos_audio_mock.mic_release_stops;
    (void)mos_audio_capture_stop();
}

void mos_audio_capture_on_suspend(void) {
    if (!mos_audio_mock.mic_active) {
        return;
    }
    ++mos_audio_mock.mic_suspend_stops;
    (void)mos_audio_capture_stop();
}
