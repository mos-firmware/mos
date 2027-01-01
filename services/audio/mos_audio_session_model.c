#include "mos_audio_session_model.h"
#include <string.h>
static bool text_fits(const char* value, unsigned cap) {
    if (!value) return false;
    unsigned i = 0;
    while (i < cap && value[i]) ++i;
    return i < cap;
}
static void bump(mos_session_model_t* m) { if (++m->revision == 0) ++m->revision; }
static bool active(const mos_session_model_t* m) { return m->active.source != MOS_SESSION_NONE; }
static mos_session_queue_t* queue_for(mos_session_model_t* m, mos_session_source_t source) {
    if (source == MOS_SESSION_MUSIC) return &m->music_queue;
    if (source == MOS_SESSION_BOOK) return &m->book_queue;
    return NULL;
}
static void queue_clear(mos_session_queue_t* q) {
    if (q != NULL) memset(q, 0, sizeof(*q));
}
/* Copy the owned entry into the active track, preserving current route/volume
 * and forgetting any transient pause/position of the previous entry. */
static void advance_to(mos_session_model_t* m, mos_session_queue_t* q, uint32_t index,
                       mos_session_source_t source) {
    mos_session_track_t next = {0};
    next.source = source;
    next.state = MOS_SESSION_PLAYING;
    next.route = m->active.route;
    next.volume = m->active.volume;
    next.user_paused = false;
    memcpy(next.path, q->entries[index].path, strlen(q->entries[index].path) + 1);
    memcpy(next.title, q->entries[index].title, strlen(q->entries[index].title) + 1);
    q->index = index;
    m->active = next;
    bump(m);
}
void mos_session_model_init(mos_session_model_t* m, uint32_t route, int32_t volume) {
    if (!m) return;
    memset(m, 0, sizeof(*m));
    m->active.route = route;
    m->active.volume = volume >= 0 && volume <= 100 ? volume : 50;
    m->revision = 1;
}
int mos_session_model_start(mos_session_model_t* m, mos_session_source_t source,
                            const char* path, const char* title) {
    if (!m || source < MOS_SESSION_MUSIC || source > MOS_SESSION_VOICE || !path || !path[0] ||
        !text_fits(path, MOS_SESSION_PATH_BYTES) || !text_fits(title, MOS_SESSION_TITLE_BYTES))
        return MOS_SESSION_INVALID;
    if (m->interruptions) return MOS_SESSION_BUSY;
    /* Copy first: callers may pass pointers into the current snapshot. */
    mos_session_track_t next = {0};
    next.source = source; next.state = MOS_SESSION_PLAYING;
    next.route = m->active.route; next.volume = m->active.volume;
    memcpy(next.path, path, strlen(path) + 1);
    memcpy(next.title, title, strlen(title) + 1);
    if (m->active.source == MOS_SESSION_MUSIC && source != MOS_SESSION_MUSIC) {
        m->remembered_music = m->active; m->music_available = true;
    } else if (source == MOS_SESSION_MUSIC) {
        memset(&m->remembered_music, 0, sizeof(m->remembered_music)); m->music_available = false;
    }
    /* An explicit single-track play replaces that source's owned queue. */
    queue_clear(queue_for(m, source));
    m->active = next; bump(m); return MOS_SESSION_OK;
}
int mos_session_model_queue_set(mos_session_model_t* m, mos_session_source_t source,
                                const mos_session_queue_entry_t* entries, uint32_t count,
                                uint32_t start_index) {
    if (!m) return MOS_SESSION_INVALID;
    mos_session_queue_t* q = queue_for(m, source);
    if (q == NULL) return MOS_SESSION_UNSUPPORTED;
    if (count > MOS_SESSION_QUEUE_MAX) return MOS_SESSION_INVALID;
    if (count > 0) {
        if (entries == NULL || start_index >= count) return MOS_SESSION_INVALID;
        for (uint32_t i = 0; i < count; ++i) {
            if (entries[i].path[0] == '\0' || !text_fits(entries[i].path, MOS_SESSION_PATH_BYTES) ||
                !text_fits(entries[i].title, MOS_SESSION_TITLE_BYTES))
                return MOS_SESSION_INVALID;
        }
    }
    if (m->interruptions) return MOS_SESSION_BUSY;
    memset(q, 0, sizeof(*q));
    q->count = count;
    q->index = count > 0 ? start_index : 0;
    for (uint32_t i = 0; i < count; ++i) {
        memcpy(q->entries[i].path, entries[i].path, strlen(entries[i].path) + 1);
        memcpy(q->entries[i].title, entries[i].title, strlen(entries[i].title) + 1);
    }
    bump(m);
    return MOS_SESSION_OK;
}
int mos_session_model_queue_reset(mos_session_model_t* m, mos_session_source_t source,
                                  uint32_t count, uint32_t start_index) {
    if (!m) return MOS_SESSION_INVALID;
    mos_session_queue_t* q = queue_for(m, source);
    if (q == NULL) return MOS_SESSION_UNSUPPORTED;
    if (count > MOS_SESSION_QUEUE_MAX || (count > 0 && start_index >= count)) {
        return MOS_SESSION_INVALID;
    }
    if (m->interruptions) return MOS_SESSION_BUSY;
    memset(q, 0, sizeof(*q));
    q->count = count;
    q->index = count > 0 ? start_index : 0;
    bump(m);
    return MOS_SESSION_OK;
}
int mos_session_model_queue_put(mos_session_model_t* m, mos_session_source_t source,
                                uint32_t index, const char* path, const char* title) {
    if (!m || !path || !title) return MOS_SESSION_INVALID;
    mos_session_queue_t* q = queue_for(m, source);
    if (q == NULL) return MOS_SESSION_UNSUPPORTED;
    if (index >= q->count || path[0] == '\0' ||
        !text_fits(path, MOS_SESSION_PATH_BYTES) || !text_fits(title, MOS_SESSION_TITLE_BYTES)) {
        return MOS_SESSION_INVALID;
    }
    memcpy(q->entries[index].path, path, strlen(path) + 1);
    memcpy(q->entries[index].title, title, strlen(title) + 1);
    return MOS_SESSION_OK;
}
int mos_session_model_queue_play(mos_session_model_t* m, mos_session_source_t source,
                                 uint32_t index) {
    if (!m) return MOS_SESSION_INVALID;
    mos_session_queue_t* q = queue_for(m, source);
    if (q == NULL) return MOS_SESSION_UNSUPPORTED;
    if (m->interruptions) return MOS_SESSION_BUSY;
    if (q->count == 0 || index >= q->count) return MOS_SESSION_INVALID;
    /* Remembering Music follows the single-active-source policy: a Book entry
     * remembers the previously active Music track; the owned Music queue and
     * its index stay intact. Starting Music clears the remembered entry. */
    if (m->active.source == MOS_SESSION_MUSIC && source != MOS_SESSION_MUSIC) {
        m->remembered_music = m->active;
        m->music_available = true;
    } else if (source == MOS_SESSION_MUSIC) {
        memset(&m->remembered_music, 0, sizeof(m->remembered_music));
        m->music_available = false;
    }
    advance_to(m, q, index, source);
    return MOS_SESSION_OK;
}
int mos_session_model_next(mos_session_model_t* m) {
    if (!m) return MOS_SESSION_INVALID;
    mos_session_source_t source = m->active.source;
    mos_session_queue_t* q = queue_for(m, source);
    if (q == NULL || q->count == 0) return MOS_SESSION_UNSUPPORTED;
    if (m->interruptions) return MOS_SESSION_BUSY;
    if (q->index + 1 >= q->count) return MOS_SESSION_INVALID;
    advance_to(m, q, q->index + 1, source);
    ++m->next_requests;
    return MOS_SESSION_OK;
}
int mos_session_model_prev(mos_session_model_t* m) {
    if (!m) return MOS_SESSION_INVALID;
    mos_session_source_t source = m->active.source;
    mos_session_queue_t* q = queue_for(m, source);
    if (q == NULL || q->count == 0) return MOS_SESSION_UNSUPPORTED;
    if (m->interruptions) return MOS_SESSION_BUSY;
    if (q->index == 0) return MOS_SESSION_INVALID;
    advance_to(m, q, q->index - 1, source);
    ++m->prev_requests;
    return MOS_SESSION_OK;
}
bool mos_session_model_eof_advance(mos_session_model_t* m) {
    if (!m) return false;
    mos_session_source_t source = m->active.source;
    mos_session_queue_t* q = queue_for(m, source);
    if (q == NULL || q->count == 0 || q->index + 1 >= q->count) return false;
    advance_to(m, q, q->index + 1, source);
    return true;
}
int mos_session_model_pause(mos_session_model_t* m) {
    if (!m || !active(m) || m->active.state == MOS_SESSION_IDLE) return MOS_SESSION_INVALID;
    if (!m->active.user_paused) {
        m->active.user_paused = true; m->active.state = MOS_SESSION_PAUSED; bump(m);
    }
    return MOS_SESSION_OK;
}
int mos_session_model_resume(mos_session_model_t* m) {
    if (!m || !active(m) || m->active.state == MOS_SESSION_IDLE) return MOS_SESSION_INVALID;
    if (m->interruptions) return MOS_SESSION_BUSY;
    if (m->active.state != MOS_SESSION_PLAYING || m->active.user_paused) {
        m->active.user_paused = false; m->active.state = MOS_SESSION_PLAYING; bump(m);
    }
    return MOS_SESSION_OK;
}
int mos_session_model_stop(mos_session_model_t* m) {
    if (!m) return MOS_SESSION_INVALID;
    if (active(m)) {
        uint32_t route = m->active.route; int32_t volume = m->active.volume;
        memset(&m->active, 0, sizeof(m->active));
        m->active.route = route; m->active.volume = volume; bump(m);
    }
    return MOS_SESSION_OK;
}
int mos_session_model_restore_music(mos_session_model_t* m) {
    if (!m || !m->music_available) return MOS_SESSION_INVALID;
    if (m->interruptions) return MOS_SESSION_BUSY;
    uint32_t route = m->active.route; int32_t volume = m->active.volume;
    m->active = m->remembered_music;
    /* Route and gain are current user controls, not stale music metadata. */
    m->active.route = route; m->active.volume = volume;
    m->active.state = m->active.user_paused ? MOS_SESSION_PAUSED : MOS_SESSION_PLAYING;
    memset(&m->remembered_music, 0, sizeof(m->remembered_music)); m->music_available = false;
    bump(m); return MOS_SESSION_OK;
}
int mos_session_model_interrupt(mos_session_model_t* m, uint32_t reason, bool begin) {
    if (!m || (reason != MOS_SESSION_CALL && reason != MOS_SESSION_RING && reason != MOS_SESSION_RECORD))
        return MOS_SESSION_INVALID;
    if (begin) {
        if (m->interruptions & reason) return MOS_SESSION_OK;
        if (reason == MOS_SESSION_RECORD && (m->interruptions & (MOS_SESSION_CALL | MOS_SESSION_RING)))
            return MOS_SESSION_BUSY;
        if (!m->interruptions) m->restore_route = m->active.route;
        m->interruptions |= reason;
        if (active(m) && m->active.state == MOS_SESSION_PLAYING) m->active.state = MOS_SESSION_PAUSED;
    } else {
        if (!(m->interruptions & reason)) return MOS_SESSION_OK;
        m->interruptions &= ~reason;
        if (!m->interruptions) {
            m->active.route = m->restore_route;
            if (active(m) && m->active.state != MOS_SESSION_IDLE)
                m->active.state = m->active.user_paused ? MOS_SESSION_PAUSED : MOS_SESSION_PLAYING;
        }
    }
    bump(m); return MOS_SESSION_OK;
}
int mos_session_model_position(mos_session_model_t* m, uint32_t pos, uint32_t duration, bool ended) {
    if (!m || !active(m)) return MOS_SESSION_INVALID;
    if (duration && pos > duration) pos = duration;
    mos_session_state_t state = ended ? MOS_SESSION_IDLE : m->active.state;
    if (pos != m->active.position_ms || duration != m->active.duration_ms || state != m->active.state) {
        m->active.position_ms = pos; m->active.duration_ms = duration; m->active.state = state; bump(m);
    }
    return MOS_SESSION_OK;
}
int mos_session_model_route(mos_session_model_t* m, uint32_t route) {
    if (!m || (route != 1 && route != 2)) return MOS_SESSION_INVALID;
    if (m->interruptions) return MOS_SESSION_BUSY;
    if (m->active.route != route) { m->active.route = route; bump(m); }
    return MOS_SESSION_OK;
}
int mos_session_model_volume(mos_session_model_t* m, int32_t volume) {
    if (!m || volume < 0 || volume > 100) return MOS_SESSION_INVALID;
    if (m->active.volume != volume) { m->active.volume = volume; bump(m); }
    return MOS_SESSION_OK;
}
