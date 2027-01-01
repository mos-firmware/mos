#pragma once
/* Pure service-owned playback policy. Call under the service session mutex.
 * No app callbacks, file handles, decoder state or borrowed strings live here.
 * The hardware adapter commits a candidate only after its command succeeds.
 *
 * P1-03c adds the bounded, owned per-source playback queues (Music/Book): paths
 * and titles are copied, no app pointer/callback/poll is retained, and EOF
 * advances to the next owned entry without a loaded source app. */
#include <stdbool.h>
#include <stdint.h>
#define MOS_SESSION_PATH_BYTES 512
#define MOS_SESSION_TITLE_BYTES 128
#define MOS_SESSION_QUEUE_MAX 16
typedef enum { MOS_SESSION_NONE, MOS_SESSION_MUSIC, MOS_SESSION_BOOK, MOS_SESSION_VOICE } mos_session_source_t;
typedef enum { MOS_SESSION_IDLE, MOS_SESSION_PLAYING, MOS_SESSION_PAUSED } mos_session_state_t;
enum { MOS_SESSION_CALL=1u, MOS_SESSION_RING=2u, MOS_SESSION_RECORD=4u };
enum { MOS_SESSION_OK=0, MOS_SESSION_INVALID=-1, MOS_SESSION_BUSY=-2, MOS_SESSION_UNSUPPORTED=-3 };
typedef struct {
    mos_session_source_t source;
    mos_session_state_t state;
    char path[MOS_SESSION_PATH_BYTES];
    char title[MOS_SESSION_TITLE_BYTES];
    uint32_t position_ms, duration_ms, route;
    int32_t volume;
    bool user_paused;
} mos_session_track_t;
typedef struct {
    char path[MOS_SESSION_PATH_BYTES];
    char title[MOS_SESSION_TITLE_BYTES];
} mos_session_queue_entry_t;
typedef struct {
    uint32_t count;
    uint32_t index;
    mos_session_queue_entry_t entries[MOS_SESSION_QUEUE_MAX];
} mos_session_queue_t;
typedef struct {
    mos_session_track_t active, remembered_music;
    uint32_t interruptions, restore_route, revision;
    uint32_t next_requests, prev_requests; /* accepted owned-queue transitions */
    bool music_available;
    mos_session_queue_t music_queue, book_queue;
} mos_session_model_t;
void mos_session_model_init(mos_session_model_t* model, uint32_t route, int32_t volume);
int mos_session_model_start(mos_session_model_t* model, mos_session_source_t source,
                            const char* path, const char* title);
int mos_session_model_pause(mos_session_model_t* model);
int mos_session_model_resume(mos_session_model_t* model);
int mos_session_model_stop(mos_session_model_t* model);
int mos_session_model_restore_music(mos_session_model_t* model);
int mos_session_model_interrupt(mos_session_model_t* model, uint32_t reason, bool begin);
int mos_session_model_position(mos_session_model_t* model, uint32_t position_ms,
                              uint32_t duration_ms, bool ended);
int mos_session_model_route(mos_session_model_t* model, uint32_t route);
int mos_session_model_volume(mos_session_model_t* model, int32_t volume);

/* Owned queue policy (P1-03c). Count 0 clears the source's queue; entries are
 * copied, never borrowed. A direct mos_session_model_start() of a source also
 * clears that source's queue (an explicit single-track play replaces it).
 * Queue set does not start/stop playback; it only replaces entries and the
 * current index (and is BUSY while an interruption owns audio). VOICE has no
 * queue: set/play/next/prev are UNSUPPORTED. Starting Music clears remembered
 * Music, starting Book remembers the active Music track while leaving the owned
 * Music queue/index intact. */
int mos_session_model_queue_set(mos_session_model_t* model, mos_session_source_t source,
                                const mos_session_queue_entry_t* entries, uint32_t count,
                                uint32_t start_index);
/* Adapter helpers used by the service to rebuild a queue in its own storage
 * without a large stack copy: reset validates source/count/index/interruption
 * and commits count/index (clearing entries), put copies one pre-validated
 * entry (path/title must fit, path non-empty). The caller validates every
 * entry before reset so a failed put cannot leave a partial queue. */
int mos_session_model_queue_reset(mos_session_model_t* model, mos_session_source_t source,
                                  uint32_t count, uint32_t start_index);
int mos_session_model_queue_put(mos_session_model_t* model, mos_session_source_t source,
                                uint32_t index, const char* path, const char* title);
int mos_session_model_queue_play(mos_session_model_t* model, mos_session_source_t source,
                                 uint32_t index);
/* next/prev: OK (index advanced, counter bumped), BUSY during interruption,
 * INVALID at the first/last boundary, UNSUPPORTED with no own queue / VOICE /
 * idle source. No state or counter mutation on a non-OK result. */
int mos_session_model_next(mos_session_model_t* model);
int mos_session_model_prev(mos_session_model_t* model);
/* EOF completion: if the active source owns a queue with a following entry,
 * advance to it and return true (caller restarts the decoder generation). When
 * there is no following entry return false and leave the track for the caller's
 * existing end-of-session handling. Does not bump next_requests. */
bool mos_session_model_eof_advance(mos_session_model_t* model);
