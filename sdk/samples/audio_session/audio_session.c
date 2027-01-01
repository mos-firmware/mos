/* Service-owned audio session simulator contract consumer (P1-03a).
 *
 * Exercises the append-only public ABI: feature/capability checks, old-table
 * fallback, owned snapshot validation, Music -> Book replacement with music
 * position remembered, seek/volume/route, explicit unsupported next/prev,
 * pause/resume and restore_music. Uses only the public SDK header.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "mos_api.h"

static bool session_api_ready(const struct mos_api* api) {
    if (api == NULL || api->abi_version < MOS_ABI_VERSION) return false;
    if (!MOS_HAS_FIELD(api, audio_play_session) ||
        !MOS_HAS_FIELD(api, audio_session_info) ||
        !MOS_HAS_FIELD(api, audio_restore_music) ||
        !MOS_HAS_FIELD(api, audio_next) || !MOS_HAS_FIELD(api, audio_prev)) {
        return false;
    }
    if ((api->caps & (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION)) !=
        (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION)) {
        return false;
    }
    return api->audio_play_session != NULL && api->audio_session_info != NULL &&
           api->audio_restore_music != NULL && api->audio_next != NULL &&
           api->audio_prev != NULL && api->audio_pause != NULL &&
           api->audio_resume != NULL && api->audio_stop != NULL &&
           api->audio_seek_ms != NULL && api->audio_volume != NULL &&
           api->audio_route != NULL;
}

static bool ends_with(const char* text, const char* suffix) {
    if (text == NULL || suffix == NULL) return false;
    const size_t tl = strlen(text);
    const size_t sl = strlen(suffix);
    if (tl < sl) return false;
    return strcmp(text + tl - sl, suffix) == 0;
}

/* P1-03c queue capability is field + cap + pointer, like the documented
 * old-host fallback. The sample degrades to the session checks when absent. */
static bool queue_api_ready(const struct mos_api* api) {
    if (api == NULL) return false;
    if (!MOS_HAS_FIELD(api, audio_queue_set) ||
        !MOS_HAS_FIELD(api, audio_queue_start) ||
        !MOS_HAS_FIELD(api, audio_queue_info)) {
        return false;
    }
    if ((api->caps & (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION | MOS_CAP_AUDIO_QUEUE)) !=
        (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION | MOS_CAP_AUDIO_QUEUE)) {
        return false;
    }
    return api->audio_queue_set != NULL && api->audio_queue_start != NULL &&
           api->audio_queue_info != NULL;
}

static void queue_text(char* dst, const char* src) {
    while (*src != '\0') *dst++ = *src++;
    *dst = '\0';
}

static void queue_init(mos_audio_queue_t* queue, uint32_t count, uint32_t start_index) {
    memset(queue, 0, sizeof(*queue));
    queue->struct_size = (uint32_t)sizeof(*queue);
    queue->version = MOS_AUDIO_QUEUE_VERSION;
    queue->count = count;
    queue->start_index = start_index;
    queue_text(queue->paths[0], "music/track1.mp3");
    queue_text(queue->titles[0], "Track One");
    queue_text(queue->paths[1], "music/track2.mp3");
    queue_text(queue->titles[1], "Track Two");
    queue_text(queue->paths[2], "music/track3.mp3");
    queue_text(queue->titles[2], "Track Three");
}

static void queue_info_init(mos_audio_queue_info_t* info) {
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    info->version = MOS_AUDIO_QUEUE_VERSION;
}

static void session_init(mos_audio_session_t* info) {
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    info->version = MOS_AUDIO_SESSION_VERSION;
}

int mos_app_main(int argc, char** argv) {
    if (argc != 1 || argv == NULL || argv[0] == NULL) return 1;
    const struct mos_api* api = (const struct mos_api*)argv[0];

#define CHECK(cond, code)     \
    do {                      \
        if (!(cond)) return (code); \
    } while (0)

    CHECK(session_api_ready(api), 2);

    struct mos_api old = *api;
    old.struct_size = (uint32_t)offsetof(struct mos_api, audio_play_session);
    CHECK(!MOS_HAS_FIELD(&old, audio_play_session), 3);
    CHECK(!MOS_HAS_FIELD(&old, audio_session_info), 4);
    CHECK(!session_api_ready(&old), 5);
    old = *api;
    old.audio_session_info = NULL;
    CHECK(!session_api_ready(&old), 6);
    old = *api;
    old.caps &= ~(mos_caps_t)MOS_CAP_AUDIO_SESSION;
    CHECK(!session_api_ready(&old), 7);

    void* host = api->host_context;
    mos_audio_session_t info;
    session_init(&info);
    info.version = 99;
    info.revision = 0x1234u;
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) ==
              MOS_ERR_UNSUPPORTED,
          8);
    CHECK(info.revision == 0x1234u, 9);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, 8) == MOS_ERR_INVALID, 10);
    CHECK(api->audio_session_info(host, NULL, (uint32_t)sizeof(info)) == MOS_ERR_INVALID,
          11);
    info.struct_size = 0;
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_ERR_INVALID,
          12);

    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK, 13);
    CHECK(info.source == MOS_AUDIO_SOURCE_NONE && info.state == MOS_AUDIO_PLAYBACK_IDLE,
          14);
    CHECK(info.title[0] == '\0' && info.path[0] == '\0', 15);
    CHECK(info.route == MOS_AUDIO_ROUTE_LOCAL || info.route == MOS_AUDIO_ROUTE_BT, 16);
    CHECK(info.volume >= 0 && info.volume <= 100, 17);
    const uint32_t initial_rev = info.revision;

    CHECK(api->audio_play_session(host, "", "X", MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_INVALID,
          18);
    CHECK(api->audio_play_session(host, NULL, "X", MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_INVALID,
          19);
    CHECK(api->audio_play_session(host, "music/track1.mp3", "X", MOS_AUDIO_SOURCE_NONE,
                                  0) == MOS_ERR_INVALID,
          20);
    CHECK(api->audio_play_session(host, "music/track1.mp3", "X", 4, 0) ==
              MOS_ERR_INVALID,
          21);
    CHECK(api->audio_play_session(host, "music/track1.mp3", "X", MOS_AUDIO_SOURCE_MUSIC,
                                  0x80000000u) == MOS_ERR_INVALID,
          22);

    CHECK(api->audio_play_session(host, "music/track1.mp3", "Track One",
                                  MOS_AUDIO_SOURCE_MUSIC, 0) == MOS_OK,
          23);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK, 24);
    CHECK(info.source == MOS_AUDIO_SOURCE_MUSIC &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING && info.error[0] == '\0',
          25);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING,
          56);
    CHECK(strcmp(info.title, "Track One") == 0 &&
              ends_with(info.path, "music/track1.mp3"),
          26);
    CHECK(info.revision != initial_rev, 27);

    CHECK(api->audio_seek_ms(host, 45000) == MOS_OK, 28);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.position_ms == 45000,
          29);
    CHECK(api->audio_volume(host, 55) == MOS_OK, 30);
    CHECK(api->audio_route(host, MOS_AUDIO_ROUTE_BT) == MOS_OK, 31);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.volume == 55 && info.route == MOS_AUDIO_ROUTE_BT,
          32);

    CHECK(api->audio_play_session(host, "books/ch1.mp3", "Chapter 1",
                                  MOS_AUDIO_SOURCE_BOOK, 0) == MOS_OK,
          33);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_BOOK &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING,
          34);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK, 57);
    CHECK(info.source == MOS_AUDIO_SOURCE_BOOK &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING &&
              strcmp(info.title, "Chapter 1") == 0,
          35);
    CHECK(info.volume == 55 && info.route == MOS_AUDIO_ROUTE_BT, 36);
    CHECK((info.flags & MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED) != 0, 37);

    const uint32_t next0 = info.next_request;
    const uint32_t prev0 = info.prev_request;
    const uint32_t counters_rev = info.revision;
    CHECK(api->audio_next(host) == MOS_ERR_UNSUPPORTED, 38);
    CHECK(api->audio_prev(host) == MOS_ERR_UNSUPPORTED, 40);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.next_request == next0 && info.prev_request == prev0 &&
              info.next_request == 0 && info.prev_request == 0 &&
              info.revision == counters_rev,
          39);

    CHECK(api->audio_pause(host) == MOS_OK, 42);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_PAUSED &&
              (info.flags & MOS_AUDIO_SESSION_FLAG_USER_PAUSED) != 0,
          43);
    CHECK(api->audio_resume(host) == MOS_OK, 44);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING &&
              (info.flags & MOS_AUDIO_SESSION_FLAG_USER_PAUSED) == 0,
          45);

    CHECK(api->audio_restore_music(host) == MOS_OK, 46);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING,
          47);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK, 58);
    CHECK(info.source == MOS_AUDIO_SOURCE_MUSIC &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING &&
              strcmp(info.title, "Track One") == 0 && info.position_ms == 45000,
          48);
    CHECK(info.volume == 55 && info.route == MOS_AUDIO_ROUTE_BT &&
              (info.flags & MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED) == 0,
          49);
    CHECK(api->audio_restore_music(host) == MOS_ERR_INVALID, 50);
    /* P1-04: Voice plays a canonical 16 kHz mono 16-bit PCM WAV. */
    CHECK(api->audio_play_session(host, "voice/note.wav", "Note", MOS_AUDIO_SOURCE_VOICE,
                                  0) == MOS_OK,
          64);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_VOICE &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING,
          65);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_VOICE &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING,
          66);

    CHECK(api->audio_stop(host) == MOS_OK, 51);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_NONE &&
              info.state == MOS_AUDIO_PLAYBACK_IDLE,
          52);
    CHECK(info.route == MOS_AUDIO_ROUTE_BT && info.volume == 55, 53);
    CHECK(api->audio_next(host) == MOS_ERR_UNSUPPORTED, 54);
    CHECK(api->audio_prev(host) == MOS_ERR_UNSUPPORTED, 60);
    CHECK(api->audio_pause(host) == MOS_ERR_INVALID, 55);

    /* Simulator fault convention: a ".bad" path completes as decoder ERROR. */
    CHECK(api->audio_play_session(host, "books/bad.mp3", "Bad Book",
                                  MOS_AUDIO_SOURCE_BOOK, 0) == MOS_OK,
          61);
    session_init(&info);
    CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_ERROR &&
              info.error[0] != '\0' && info.source == MOS_AUDIO_SOURCE_BOOK &&
              strcmp(info.title, "Bad Book") == 0,
          62);
    CHECK(api->audio_stop(host) == MOS_OK, 63);

    /* P1-03c: owned queue contract is appended and feature-checked. An old
     * table/short struct/cap absence degrades to the existing session API. */
    struct mos_api old_queue = *api;
    old_queue.struct_size = (uint32_t)offsetof(struct mos_api, audio_queue_set);
    CHECK(!queue_api_ready(&old_queue), 70);
    old_queue = *api;
    old_queue.caps &= ~(mos_caps_t)MOS_CAP_AUDIO_QUEUE;
    CHECK(!queue_api_ready(&old_queue), 71);
    old_queue = *api;
    old_queue.audio_queue_start = NULL;
    CHECK(!queue_api_ready(&old_queue), 72);

    if (queue_api_ready(api)) {
        /* Static storage: the owned queue is ~10 KB, too large for an app
         * task stack on the device. */
        static mos_audio_queue_t q;
        static mos_audio_queue_info_t qi;
        queue_info_init(&qi);
        qi.version = 99;
        qi.index = 0x1234u;
        CHECK(api->audio_queue_info(host, &qi, (uint32_t)sizeof(qi)) == MOS_ERR_UNSUPPORTED, 73);
        CHECK(qi.index == 0x1234u, 74);
        queue_info_init(&qi);
        CHECK(api->audio_queue_info(host, &qi, 8) == MOS_ERR_INVALID, 75);
        CHECK(api->audio_queue_info(host, NULL, (uint32_t)sizeof(qi)) == MOS_ERR_INVALID, 76);
        queue_info_init(&qi);
        CHECK(api->audio_queue_info(host, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
                  qi.source == MOS_AUDIO_SOURCE_NONE && qi.count == 0 && qi.index == 0,
              77);

        queue_init(&q, 3, 0);
        CHECK(api->audio_queue_set(host, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_VOICE,
                                   0) == MOS_ERR_UNSUPPORTED,
              78);
        CHECK(api->audio_queue_set(host, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC,
                                   1) == MOS_ERR_INVALID,
              79);
        CHECK(api->audio_queue_set(host, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_NONE,
                                   0) == MOS_ERR_INVALID,
              80);
        queue_init(&q, 3, 3);
        CHECK(api->audio_queue_set(host, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC,
                                   0) == MOS_ERR_INVALID,
              81);
        CHECK(api->audio_queue_start(host, MOS_AUDIO_SOURCE_VOICE, 0) ==
                  MOS_ERR_UNSUPPORTED,
              82);

        /* Set, start, and observe the owned entry (STARTING -> PLAYING). */
        queue_init(&q, 3, 0);
        CHECK(api->audio_queue_set(host, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC,
                                   0) == MOS_OK,
              83);
        CHECK(api->audio_queue_start(host, MOS_AUDIO_SOURCE_MUSIC, 0) == MOS_OK, 84);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.source == MOS_AUDIO_SOURCE_MUSIC &&
                  info.state == MOS_AUDIO_PLAYBACK_STARTING &&
                  strcmp(info.title, "Track One") == 0,
              85);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.state == MOS_AUDIO_PLAYBACK_PLAYING,
              86);
        queue_info_init(&qi);
        CHECK(api->audio_queue_info(host, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
                  qi.source == MOS_AUDIO_SOURCE_MUSIC && qi.count == 3 && qi.index == 0,
              87);

        /* Explicit next/prev and queue counters. */
        CHECK(api->audio_next(host) == MOS_OK, 88);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.state == MOS_AUDIO_PLAYBACK_STARTING &&
                  strcmp(info.title, "Track Two") == 0,
              89);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.state == MOS_AUDIO_PLAYBACK_PLAYING,
              90);
        CHECK(api->audio_next(host) == MOS_OK, 91);
        session_init(&info);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  strcmp(info.title, "Track Three") == 0,
              92);
        CHECK(api->audio_next(host) == MOS_ERR_INVALID, 93);
        CHECK(api->audio_prev(host) == MOS_OK, 94);
        session_init(&info);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.next_request == 2 && info.prev_request == 1 &&
                  strcmp(info.title, "Track Two") == 0,
              95);

        /* Simulator/logger EOF convention: seeking to the end completes the
         * entry; the owned queue advances without an app callback, and the
         * last-entry EOF ends the session with the ENDED flag. */
        CHECK(api->audio_seek_ms(host, 0xFFFFFFFFu) == MOS_OK, 96);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.state == MOS_AUDIO_PLAYBACK_STARTING &&
                  strcmp(info.title, "Track Three") == 0,
              97);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.state == MOS_AUDIO_PLAYBACK_PLAYING,
              98);
        CHECK(api->audio_seek_ms(host, 0xFFFFFFFFu) == MOS_OK, 99);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.source == MOS_AUDIO_SOURCE_MUSIC &&
                  info.state == MOS_AUDIO_PLAYBACK_IDLE &&
                  (info.flags & MOS_AUDIO_SESSION_FLAG_ENDED) != 0,
              100);
        queue_info_init(&qi);
        CHECK(api->audio_queue_info(host, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
                  qi.source == MOS_AUDIO_SOURCE_MUSIC && qi.count == 3 && qi.index == 2,
              101);
        CHECK(api->audio_next(host) == MOS_ERR_INVALID, 102);

        /* Remembered Music keeps its owned queue/index across Book + restore. */
        queue_init(&q, 3, 0);
        CHECK(api->audio_queue_set(host, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC,
                                   0) == MOS_OK,
              103);
        CHECK(api->audio_queue_start(host, MOS_AUDIO_SOURCE_MUSIC, 1) == MOS_OK, 104);
        session_init(&info);
        session_init(&info);
        CHECK(api->audio_play_session(host, "books/ch1.mp3", "Chapter 1",
                                      MOS_AUDIO_SOURCE_BOOK, 0) == MOS_OK,
              105);
        session_init(&info);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  (info.flags & MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED) != 0,
              106);
        CHECK(api->audio_restore_music(host) == MOS_OK, 107);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.state == MOS_AUDIO_PLAYBACK_STARTING,
              108);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.source == MOS_AUDIO_SOURCE_MUSIC &&
                  info.state == MOS_AUDIO_PLAYBACK_PLAYING &&
                  strcmp(info.title, "Track Two") == 0,
              109);
        queue_info_init(&qi);
        CHECK(api->audio_queue_info(host, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
                  qi.source == MOS_AUDIO_SOURCE_MUSIC && qi.count == 3 && qi.index == 1,
              110);

        /* Missing/unopenable owned entry surfaces observed ERROR and is not
         * silently skipped; clearing the queue makes next/prev unsupported. */
        queue_init(&q, 1, 0);
        queue_text(q.paths[0], "books/bad.mp3");
        queue_text(q.titles[0], "Bad Entry");
        CHECK(api->audio_queue_set(host, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_BOOK,
                                   0) == MOS_OK,
              111);
        CHECK(api->audio_queue_start(host, MOS_AUDIO_SOURCE_BOOK, 0) == MOS_OK, 112);
        session_init(&info);
        CHECK(api->audio_session_info(host, &info, (uint32_t)sizeof(info)) == MOS_OK &&
                  info.source == MOS_AUDIO_SOURCE_BOOK &&
                  info.state == MOS_AUDIO_PLAYBACK_ERROR && info.error[0] != '\0' &&
                  strcmp(info.title, "Bad Entry") == 0,
              113);
        queue_info_init(&qi);
        CHECK(api->audio_queue_info(host, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
                  qi.source == MOS_AUDIO_SOURCE_BOOK && qi.count == 1 && qi.index == 0,
              114);
        queue_init(&q, 0, 0);
        CHECK(api->audio_queue_set(host, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_BOOK,
                                   0) == MOS_OK,
              115);
        CHECK(api->audio_next(host) == MOS_ERR_UNSUPPORTED, 116);
        queue_info_init(&qi);
        CHECK(api->audio_queue_info(host, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
                  qi.count == 0 && qi.index == 0,
              117);
        CHECK(api->audio_stop(host) == MOS_OK, 118);
    }

    if (api->label != NULL && api->root != NULL) {
        mos_rect_t rect = {24, 24, api->width - 48, 64};
        api->label(host, api->root(host), rect, "Audio session API: passed");
    }
    return 0;
#undef CHECK
}
