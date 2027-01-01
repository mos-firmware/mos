static void session_init(mos_audio_session_t* info) {
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    info->version = MOS_AUDIO_SESSION_VERSION;
}

static void test_audio_session(const char* sd) {
    char app_data[512];
    char expect[700];
    mos_audio_info_t legacy;
    mos_audio_session_t info;

    make_app(sd, "mute", "[]");
    make_app(sd, "player", "[\"audio\"]");
    mos_abi_init();
    CHECK(mos_registry_scan() >= 3, "session apps missing: %d", mos_registry_count());
    CHECK(mos_registry_find("player") != NULL, "session player not registered");

    /* --- permission/capability gates ------------------------------------ */
    mos_audio_mock_reset();
    mos_abi_bind_app("mute");
    const struct mos_api* api = mos_abi_table();
    CHECK((api->caps & (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION)) == 0,
          "audio caps advertised without the permission");
    session_init(&info);
    int calls = mos_audio_mock.calls;
    CHECK(api->audio_play_session(NULL, "song.mp3", "Song", MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_DENIED,
          "session play not denied");
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_ERR_DENIED,
          "session info not denied");
    CHECK(api->audio_restore_music(NULL) == MOS_ERR_DENIED, "restore not denied");
    CHECK(api->audio_next(NULL) == MOS_ERR_DENIED, "next not denied");
    CHECK(api->audio_prev(NULL) == MOS_ERR_DENIED, "prev not denied");
    CHECK(mos_audio_mock.calls == calls, "denied session call reached service");

    mos_abi_bind_app("player");
    api = mos_abi_table();
    CHECK((api->caps & (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION)) ==
              (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION),
          "session caps missing with the permission");
    struct mos_api* mutable_table = mos_abi_table();
    mutable_table->caps &= ~(mos_caps_t)MOS_CAP_AUDIO_SESSION;
    CHECK(api->audio_play_session(NULL, "song.mp3", "Song", MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_DENIED,
          "session play allowed without MOS_CAP_AUDIO_SESSION");
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_ERR_DENIED,
          "session info allowed without MOS_CAP_AUDIO_SESSION");
    mutable_table->caps |= MOS_CAP_AUDIO_SESSION;
    mutable_table->caps &= ~(mos_caps_t)MOS_CAP_AUDIO;
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_ERR_DENIED,
          "session info allowed without MOS_CAP_AUDIO");
    mutable_table->caps |= MOS_CAP_AUDIO;

    /* --- snapshot validation before state changes ----------------------- */
    session_init(&info);
    info.version = 99;
    info.revision = 0x1234u;
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) ==
              MOS_ERR_UNSUPPORTED,
          "bad session version accepted");
    CHECK(info.revision == 0x1234u, "version error modified the buffer");
    info.version = MOS_AUDIO_SESSION_VERSION;
    CHECK(api->audio_session_info(NULL, &info, 8) == MOS_ERR_INVALID,
          "short session buffer accepted");
    CHECK(info.revision == 0x1234u, "short buffer modified the output");
    CHECK(api->audio_session_info(NULL, NULL, (uint32_t)sizeof(info)) == MOS_ERR_INVALID,
          "NULL session output accepted");
    info.struct_size = 0;
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_ERR_INVALID,
          "session struct_size mismatch accepted");

    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK,
          "idle session info");
    CHECK(info.source == MOS_AUDIO_SOURCE_NONE && info.state == MOS_AUDIO_PLAYBACK_IDLE,
          "idle source/state %u/%u", (unsigned)info.source, (unsigned)info.state);
    CHECK(info.route == MOS_AUDIO_ROUTE_LOCAL && info.volume == 70,
          "idle route/volume %u/%d", (unsigned)info.route, (int)info.volume);
    CHECK(info.title[0] == '\0' && info.path[0] == '\0', "idle strings not empty");

    /* --- argument validation -------------------------------------------- */
    calls = mos_audio_mock.calls;
    CHECK(api->audio_play_session(NULL, "", "X", MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_INVALID,
          "empty session path accepted");
    CHECK(api->audio_play_session(NULL, NULL, "X", MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_INVALID,
          "NULL session path accepted");
    CHECK(api->audio_play_session(NULL, "a.mp3", "X", MOS_AUDIO_SOURCE_NONE, 0) ==
              MOS_ERR_INVALID,
          "NONE source accepted");
    CHECK(api->audio_play_session(NULL, "a.mp3", "X", 99, 0) == MOS_ERR_INVALID,
          "unknown source accepted");
    CHECK(api->audio_play_session(NULL, "a.mp3", "X", MOS_AUDIO_SOURCE_MUSIC, 0x80000000u) ==
              MOS_ERR_INVALID,
          "unknown session flags accepted");
    CHECK(mos_audio_mock.calls == calls, "invalid session args reached service");

    /* --- music start, seek, volume, route ------------------------------- */
    mos_audio_mock_reset();
    uint32_t rev_before = info.revision;
    CHECK(api->audio_play_session(NULL, "music/one.mp3", "Track One",
                                  MOS_AUDIO_SOURCE_MUSIC, 0) == MOS_OK,
          "session music play");
    mos_app_data_path(app_data, sizeof(app_data), "player");
    snprintf(expect, sizeof(expect), "%s/music/one.mp3", app_data);
    CHECK(strcmp(mos_audio_mock.last_path, expect) == 0, "session path %s (want %s)",
          mos_audio_mock.last_path, expect);
    CHECK(mos_audio_mock.last_source == MOS_AUDIO_SOURCE_MUSIC &&
              strcmp(mos_audio_mock.last_title, "Track One") == 0,
          "session metadata source/title");
    CHECK(!mos_audio_mock.loop_on, "loop leaked into session play");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK,
          "session info after play");
    CHECK(info.source == MOS_AUDIO_SOURCE_MUSIC &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING,
          "music request reported observed STARTING, not false PLAYING");
    CHECK(info.error[0] == '\0', "starting snapshot has error text");
    CHECK(strcmp(info.title, "Track One") == 0 && strcmp(info.path, expect) == 0,
          "music title/path %s / %s", info.title, info.path);
    CHECK(info.position_ms == 0 && info.duration_ms == 0, "music start position");
    CHECK(info.route == MOS_AUDIO_ROUTE_LOCAL && info.volume == 70, "music route/volume");
    CHECK(info.revision != rev_before, "session play did not bump revision");
    CHECK((info.flags & MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED) == 0,
          "remembered flag set with no replacement");
    const uint32_t start_rev = info.revision;
    CHECK(mos_audio_mock_decoder_ack() == MOS_AUDIO_OK, "decoder ack");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_MUSIC &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING && info.revision != start_rev,
          "music source/observed PLAYING after decoder ack");

    CHECK(api->audio_seek_ms(NULL, 45000) == MOS_OK, "session seek");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.position_ms == 45000,
          "session seek position %u", (unsigned)info.position_ms);
    CHECK(api->audio_volume(NULL, 65) == MOS_OK, "session volume");
    CHECK(api->audio_route(NULL, MOS_AUDIO_ROUTE_BT) == MOS_OK, "session route bt");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.volume == 65 && info.route == MOS_AUDIO_ROUTE_BT,
          "session volume/route %d/%u", (int)info.volume, (unsigned)info.route);

    /* Legacy audio_info still mirrors the session-driven track/state. */
    CHECK(api->audio_info(NULL, &legacy) == MOS_OK && legacy.state == MOS_AUDIO_PLAYING &&
              strcmp(legacy.track, "music/one.mp3") == 0 &&
              legacy.route == MOS_AUDIO_ROUTE_BT && legacy.volume == 65,
          "legacy audio_info not mirrored");

    /* --- book replaces music and remembers it --------------------------- */
    uint32_t music_rev = info.revision;
    CHECK(api->audio_play_session(NULL, "books/ch1.mp3", "Chapter 1",
                                  MOS_AUDIO_SOURCE_BOOK, 0) == MOS_OK,
          "session book play");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_BOOK &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING,
          "book request observed STARTING");
    CHECK(mos_audio_mock_decoder_ack() == MOS_AUDIO_OK, "book decoder ack");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK,
          "info after book play");
    CHECK(info.source == MOS_AUDIO_SOURCE_BOOK && info.state == MOS_AUDIO_PLAYBACK_PLAYING &&
              strcmp(info.title, "Chapter 1") == 0,
          "book source/title");
    CHECK(info.route == MOS_AUDIO_ROUTE_BT && info.volume == 65,
          "route/volume not preserved across source replacement");
    CHECK((info.flags & MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED) != 0,
          "music not remembered after book start");
    CHECK((info.flags & MOS_AUDIO_SESSION_FLAG_USER_PAUSED) == 0, "unexpected user pause");
    CHECK(info.revision != music_rev, "source replacement did not bump revision");

    /* --- app switch/release does not kill the service-owned session ----- */
    mos_abi_release_app();
    mos_abi_bind_app("player");
    api = mos_abi_table();
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_BOOK &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING &&
              strcmp(info.title, "Chapter 1") == 0 &&
              strstr(info.path, "books/ch1.mp3") != NULL,
          "session did not persist across app release/rebind");

    /* --- next/prev are explicitly unsupported (reserved, no mutation) --- */
    uint32_t old_next = info.next_request;
    uint32_t old_prev = info.prev_request;
    uint32_t counters_rev = info.revision;
    CHECK(api->audio_next(NULL) == MOS_ERR_UNSUPPORTED, "session next not unsupported");
    CHECK(api->audio_prev(NULL) == MOS_ERR_UNSUPPORTED, "session prev not unsupported");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.next_request == old_next && info.prev_request == old_prev &&
              info.next_request == 0 && info.prev_request == 0 &&
              info.revision == counters_rev,
          "next/prev mutated counters or revision");

    /* --- user pause/resume ---------------------------------------------- */
    CHECK(api->audio_pause(NULL) == MOS_OK, "session pause");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_PAUSED &&
              (info.flags & MOS_AUDIO_SESSION_FLAG_USER_PAUSED) != 0 &&
              (info.flags & MOS_AUDIO_SESSION_FLAG_INTERRUPTED) == 0,
          "user pause not reflected");
    CHECK(api->audio_resume(NULL) == MOS_OK, "session resume");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING &&
              (info.flags & MOS_AUDIO_SESSION_FLAG_USER_PAUSED) == 0,
          "user resume not reflected");

    /* --- call/ring/record arbitration ----------------------------------- */
    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_CALL, true) == MOS_AUDIO_OK,
          "call begin");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_PAUSED && info.interruptions ==
                                                              MOS_AUDIO_INTERRUPT_CALL &&
              (info.flags & MOS_AUDIO_SESSION_FLAG_INTERRUPTED) != 0 &&
              (info.flags & MOS_AUDIO_SESSION_FLAG_USER_PAUSED) == 0,
          "call interrupt snapshot");
    calls = mos_audio_mock.calls;
    CHECK(api->audio_play_session(NULL, "x.mp3", "X", MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_BUSY,
          "play not busy during call");
    CHECK(api->audio_resume(NULL) == MOS_ERR_BUSY, "resume not busy during call");
    CHECK(api->audio_route(NULL, MOS_AUDIO_ROUTE_LOCAL) == MOS_ERR_BUSY,
          "route not busy during call");
    CHECK(api->audio_restore_music(NULL) == MOS_ERR_BUSY, "restore not busy during call");
    CHECK(api->audio_seek_ms(NULL, 10) == MOS_ERR_BUSY, "seek not busy during call");
    CHECK(api->audio_next(NULL) == MOS_ERR_UNSUPPORTED, "next not unsupported during call");
    CHECK(api->audio_prev(NULL) == MOS_ERR_UNSUPPORTED, "prev not unsupported during call");
    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_RECORD, true) == MOS_AUDIO_EBUSY,
          "record allowed during call");
    CHECK(api->audio_pause(NULL) == MOS_OK, "user pause during call");
    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_CALL, false) == MOS_AUDIO_OK,
          "call end");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_PAUSED && info.interruptions == 0 &&
              (info.flags & MOS_AUDIO_SESSION_FLAG_USER_PAUSED) != 0,
          "user pause did not win over call end");
    CHECK(api->audio_resume(NULL) == MOS_OK, "resume after call");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING,
          "resume after call state");

    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_RING, true) == MOS_AUDIO_OK,
          "ring begin");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_PAUSED &&
              info.interruptions == MOS_AUDIO_INTERRUPT_RING,
          "ring interrupt snapshot");
    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_RING, false) == MOS_AUDIO_OK,
          "ring end");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING && info.interruptions == 0,
          "ring end auto-resume");

    /* --- restore remembered music at its old position ------------------- */
    CHECK(api->audio_restore_music(NULL) == MOS_OK, "restore music");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING,
          "restore request observed STARTING");
    CHECK(mos_audio_mock_decoder_ack() == MOS_AUDIO_OK, "restore decoder ack");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK,
          "info after restore");
    CHECK(info.source == MOS_AUDIO_SOURCE_MUSIC && info.state == MOS_AUDIO_PLAYBACK_PLAYING &&
              strcmp(info.title, "Track One") == 0 &&
              strcmp(info.path, expect) == 0 && info.position_ms == 45000,
          "restored music title/path/position %s/%u", info.title,
          (unsigned)info.position_ms);
    CHECK(info.route == MOS_AUDIO_ROUTE_BT && info.volume == 65,
          "restore did not keep current route/volume");
    CHECK((info.flags & MOS_AUDIO_SESSION_FLAG_MUSIC_REMEMBERED) == 0,
          "remembered flag stayed set after restore");
    CHECK(api->audio_restore_music(NULL) == MOS_ERR_INVALID,
          "restore with nothing remembered accepted");

    /* --- stop preserves route/volume and clears the active source ------- */
    CHECK(api->audio_stop(NULL) == MOS_OK, "session stop");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_NONE && info.state == MOS_AUDIO_PLAYBACK_IDLE,
          "session stop state");
    CHECK(info.route == MOS_AUDIO_ROUTE_BT && info.volume == 65,
          "stop lost route/volume");
    CHECK(info.title[0] == '\0' && info.path[0] == '\0', "stop kept old strings");
    CHECK(api->audio_next(NULL) == MOS_ERR_UNSUPPORTED, "next while idle not unsupported");
    CHECK(api->audio_prev(NULL) == MOS_ERR_UNSUPPORTED, "prev while idle not unsupported");
    CHECK(api->audio_restore_music(NULL) == MOS_ERR_INVALID, "restore after stop accepted");
    CHECK(api->audio_pause(NULL) == MOS_ERR_INVALID, "pause while idle accepted");

    /* --- scripted service errors map to ABI codes ----------------------- */
    mos_audio_mock_reset();
    CHECK(api->audio_play_session(NULL, "x.mp3", "X", MOS_AUDIO_SOURCE_BOOK, 0) == MOS_OK,
          "script baseline");
    mos_audio_mock.control_rc = MOS_AUDIO_ENOTREADY;
    CHECK(api->audio_next(NULL) == MOS_ERR_UNSUPPORTED, "next not-ready mapping");
    CHECK(api->audio_prev(NULL) == MOS_ERR_UNSUPPORTED, "prev not-ready mapping");
    CHECK(api->audio_restore_music(NULL) == MOS_ERR_UNSUPPORTED, "restore not-ready mapping");
    mos_audio_mock.control_rc = MOS_AUDIO_OK;
    mos_audio_mock.play_rc = MOS_AUDIO_ENOTREADY;
    CHECK(api->audio_play_session(NULL, "x.mp3", "X", MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_UNSUPPORTED,
          "play no-service/not-ready mapping");
    mos_audio_mock.play_rc = MOS_AUDIO_EBUSY;
    CHECK(api->audio_play_session(NULL, "x.mp3", "X", MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_BUSY,
          "play busy mapping");
    mos_audio_mock.play_rc = MOS_AUDIO_OK;

    /* --- Voice/WAV (P1-04): canonical .wav plays, malformed -> ERROR ---- */
    mos_audio_mock_reset();
    CHECK(api->audio_play_session(NULL, "voice/note.wav", "Note", MOS_AUDIO_SOURCE_VOICE, 0) ==
              MOS_OK,
          "Voice/WAV play rejected after P1-04");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_VOICE &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING,
          "Voice request did not start as STARTING");
    CHECK(mos_audio_mock_decoder_ack() == MOS_AUDIO_OK, "Voice decoder ack");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_VOICE &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING,
          "Voice did not reach PLAYING after the decoder ack");
    CHECK(api->audio_play_session(NULL, "voice/bad.mp3", "Bad", MOS_AUDIO_SOURCE_VOICE, 0) ==
              MOS_OK,
          "malformed Voice request rejected before the decoder saw it");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_ERROR && info.error[0] != '\0',
          "malformed Voice did not surface observed ERROR");
    CHECK(api->audio_stop(NULL) == MOS_OK, "stop after Voice failure");

    /* --- decoder failure keeps a useful ERROR snapshot, no fake PLAYING -- */
    CHECK(api->audio_play_session(NULL, "books/bad.mp3", "Bad Book",
                                  MOS_AUDIO_SOURCE_BOOK, 0) == MOS_OK,
          "bad-file baseline");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING,
          "bad-file request starting");
    CHECK(mos_audio_mock_decoder_fail("cannot open MP3") == MOS_AUDIO_OK,
          "decoder fail helper");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_ERROR &&
              strcmp(info.error, "cannot open MP3") == 0 &&
              info.source == MOS_AUDIO_SOURCE_BOOK &&
              strcmp(info.title, "Bad Book") == 0 && info.path[0] != '\0',
          "decoder error snapshot lost metadata/error text");
    CHECK(api->audio_play_session(NULL, "a.mp3", "X", MOS_AUDIO_SOURCE_NONE, 0) ==
              MOS_ERR_INVALID,
          "invalid replacement accepted");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_ERROR &&
              strcmp(info.error, "cannot open MP3") == 0,
          "validation failure replaced the prior ERROR state");
    CHECK(api->audio_pause(NULL) == MOS_ERR_IO, "pause on errored session not IO");
    CHECK(api->audio_seek_ms(NULL, 10) == MOS_ERR_IO, "seek on errored session not IO");

    /* --- old shorter table: new fields are absent ----------------------- */
    struct mos_api old = *api;
    old.struct_size = (uint32_t)offsetof(struct mos_api, audio_play_session);
    CHECK(!MOS_HAS_FIELD(&old, audio_play_session), "old table saw audio_play_session");
    CHECK(!MOS_HAS_FIELD(&old, audio_session_info), "old table saw audio_session_info");
    CHECK(!MOS_HAS_FIELD(&old, audio_restore_music), "old table saw audio_restore_music");
    mos_abi_release_app();
}

/* ---- service-owned audio queue (P1-03c) ---------------------------------- */

static void queue_info_init(mos_audio_queue_info_t* info) {
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    info->version = MOS_AUDIO_QUEUE_VERSION;
}

static void queue_fill(mos_audio_queue_t* q, uint32_t count, uint32_t start_index) {
    memset(q, 0, sizeof(*q));
    q->struct_size = (uint32_t)sizeof(*q);
    q->version = MOS_AUDIO_QUEUE_VERSION;
    q->count = count;
    q->start_index = start_index;
    snprintf(q->paths[0], sizeof(q->paths[0]), "music/one.mp3");
    snprintf(q->titles[0], sizeof(q->titles[0]), "Track One");
    snprintf(q->paths[1], sizeof(q->paths[1]), "music/two.mp3");
    snprintf(q->titles[1], sizeof(q->titles[1]), "Track Two");
    snprintf(q->paths[2], sizeof(q->paths[2]), "music/three.mp3");
    snprintf(q->titles[2], sizeof(q->titles[2]), "Track Three");
}

static void test_audio_queue(const char* sd) {
    char app_data[512];
    char expect[700];
    mos_audio_queue_t q;
    mos_audio_queue_info_t qi;
    mos_audio_session_t info;
    int calls;

    make_app(sd, "queueplayer", "[\"audio\"]");
    mos_abi_init();
    CHECK(mos_registry_scan() >= 2, "queue apps missing: %d", mos_registry_count());
    CHECK(mos_registry_find("queueplayer") != NULL, "queue player not registered");
    mos_abi_bind_app("queueplayer");
    const struct mos_api* api = mos_abi_table();
    mos_audio_mock_reset();
    CHECK((api->caps & MOS_CAP_AUDIO_QUEUE) != 0,
          "queue cap not advertised on a queue-capable host");
    CHECK(MOS_HAS_FIELD(api, audio_queue_set) && MOS_HAS_FIELD(api, audio_queue_start) &&
              MOS_HAS_FIELD(api, audio_queue_info),
          "queue fields missing from the new table");

    /* Old/P1-03a host: no queue cap, fields deny, next/prev stay unsupported. */
    const int saved_next = mos_audio_mock.nexts;
    mos_audio_mock.queue_ready = false;
    mos_abi_bind_app("queueplayer");
    CHECK((api->caps & MOS_CAP_AUDIO_QUEUE) == 0, "old host advertised the queue cap");
    calls = mos_audio_mock.calls;
    queue_fill(&q, 2, 0);
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_DENIED,
          "queue set allowed on an old host");
    CHECK(api->audio_queue_start(NULL, MOS_AUDIO_SOURCE_MUSIC, 0) == MOS_ERR_DENIED,
          "queue start allowed on an old host");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_ERR_DENIED,
          "queue info allowed on an old host");
    CHECK(mos_audio_mock.calls == calls, "denied old-host queue calls reached the service");
    CHECK(api->audio_next(NULL) == MOS_ERR_UNSUPPORTED, "old host next not unsupported");
    CHECK(api->audio_prev(NULL) == MOS_ERR_UNSUPPORTED, "old host prev not unsupported");
    CHECK(mos_audio_mock.nexts == saved_next, "old-host next/prev mutated state");
    mos_audio_mock.queue_ready = true;
    mos_abi_bind_app("queueplayer");
    CHECK((api->caps & MOS_CAP_AUDIO_QUEUE) != 0, "queue cap missing after old-host probe");

    /* Snapshot and input validation: output untouched, no service call. */
    queue_info_init(&qi);
    qi.version = 99;
    qi.index = 0x1234u;
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_ERR_UNSUPPORTED,
          "bad queue-info version accepted");
    CHECK(qi.index == 0x1234u, "version error modified queue info");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, 8) == MOS_ERR_INVALID, "short queue info accepted");
    CHECK(api->audio_queue_info(NULL, NULL, (uint32_t)sizeof(qi)) == MOS_ERR_INVALID,
          "NULL queue info accepted");
    qi.struct_size = 0;
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_ERR_INVALID,
          "queue info struct_size mismatch accepted");

    calls = mos_audio_mock.calls;
    queue_fill(&q, 2, 0);
    CHECK(api->audio_queue_set(NULL, NULL, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_INVALID,
          "NULL queue accepted");
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q) - 1u, MOS_AUDIO_SOURCE_MUSIC,
                               0) == MOS_ERR_INVALID,
          "short queue buffer accepted");
    q.version = 99;
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_UNSUPPORTED,
          "bad queue version accepted");
    queue_fill(&q, MOS_AUDIO_QUEUE_MAX_ENTRIES + 1, 0);
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_INVALID,
          "oversized queue accepted");
    queue_fill(&q, 2, 2);
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_INVALID,
          "out-of-range queue start accepted");
    queue_fill(&q, 2, 0);
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_NONE, 0) ==
              MOS_ERR_INVALID,
          "NONE queue source accepted");
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_VOICE, 0) ==
              MOS_ERR_UNSUPPORTED,
          "VOICE queue accepted");
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 1) ==
              MOS_ERR_INVALID,
          "unknown queue flags accepted");
    CHECK(api->audio_queue_start(NULL, MOS_AUDIO_SOURCE_VOICE, 0) == MOS_ERR_UNSUPPORTED,
          "VOICE queue start accepted");
    CHECK(api->audio_queue_start(NULL, MOS_AUDIO_SOURCE_NONE, 0) == MOS_ERR_INVALID,
          "NONE queue start accepted");
    CHECK(mos_audio_mock.calls == calls, "invalid queue args reached the service");

    /* Bounds/ownership: entries resolve through the app path rules at set time
     * and the queue survives with no app pointer kept. */
    queue_fill(&q, 3, 0);
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_OK,
          "queue set");
    memset(&q, 0x5a, sizeof(q)); /* caller storage may be reused immediately */
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK, "idle info");
    CHECK(api->audio_queue_start(NULL, MOS_AUDIO_SOURCE_MUSIC, 0) == MOS_OK, "queue start");
    mos_app_data_path(app_data, sizeof(app_data), "queueplayer");
    snprintf(expect, sizeof(expect), "%s/music/one.mp3", app_data);
    CHECK(strcmp(mos_audio_mock.last_path, expect) == 0, "queue entry path %s (want %s)",
          mos_audio_mock.last_path, expect);
    CHECK(strcmp(mos_audio_mock.last_title, "Track One") == 0, "queue entry title");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_MUSIC &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING,
          "queue start not observed STARTING");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
              qi.source == MOS_AUDIO_SOURCE_MUSIC && qi.count == 3 && qi.index == 0,
          "queue info after start %u/%u/%u", (unsigned)qi.source, (unsigned)qi.count,
          (unsigned)qi.index);
    CHECK(api->audio_next(NULL) == MOS_OK && mos_audio_mock.last_path[0] != '\0',
          "next accepted");
    CHECK(api->audio_next(NULL) == MOS_OK, "second next accepted");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_MUSIC && info.next_request == 2 &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING,
          "next counters/observed state: %u", (unsigned)info.next_request);
    const uint32_t rev_at_end = info.revision;
    CHECK(api->audio_next(NULL) == MOS_ERR_INVALID, "next at the last entry accepted");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.next_request == 2 && info.revision == rev_at_end,
          "boundary next mutated state or counters");
    CHECK(api->audio_prev(NULL) == MOS_OK, "prev at middle accepted");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.prev_request == 1,
          "prev counter %u", (unsigned)info.prev_request);
    CHECK(api->audio_prev(NULL) == MOS_OK && api->audio_prev(NULL) == MOS_ERR_INVALID,
          "prev boundary at index 0");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_OK && qi.index == 0,
          "queue index after prev %u", (unsigned)qi.index);

    /* EOF advances without an app callback; the last-entry EOF ends. */
    uint32_t next_before = 0, prev_before = 0;
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK, "info");
    next_before = info.next_request;
    prev_before = info.prev_request;
    CHECK(mos_audio_mock_eof() == MOS_AUDIO_OK, "EOF helper");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING &&
              strcmp(info.title, "Track Two") == 0 && info.next_request == next_before &&
              info.prev_request == prev_before,
          "EOF did not auto-advance to the next owned entry");
    CHECK(mos_audio_mock_eof() == MOS_AUDIO_OK, "EOF helper second");
    CHECK(mos_audio_mock_eof() == MOS_AUDIO_OK, "EOF helper last");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_MUSIC &&
              info.state == MOS_AUDIO_PLAYBACK_IDLE &&
              (info.flags & MOS_AUDIO_SESSION_FLAG_ENDED) != 0,
          "last-entry EOF did not end the session as before");
    CHECK(api->audio_next(NULL) == MOS_ERR_INVALID, "next after final EOF accepted");

    /* Missing/unopenable queue entry: observed ERROR with metadata/text and the
     * index is not silently skipped or the queue corrupted. */
    mos_audio_mock_reset();
    mos_abi_bind_app("queueplayer");
    api = mos_abi_table();
    queue_fill(&q, 2, 0);
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_BOOK, 0) ==
              MOS_OK,
          "book queue set");
    CHECK(api->audio_queue_start(NULL, MOS_AUDIO_SOURCE_BOOK, 0) == MOS_OK, "book start");
    CHECK(mos_audio_mock_decoder_fail("cannot open MP3") == MOS_AUDIO_OK, "queue entry fail");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_ERROR &&
              strcmp(info.error, "cannot open MP3") == 0 &&
              info.source == MOS_AUDIO_SOURCE_BOOK && strcmp(info.title, "Track One") == 0,
          "failed queue entry did not keep ERROR metadata/text");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
              qi.source == MOS_AUDIO_SOURCE_BOOK && qi.count == 2 && qi.index == 0,
          "failed queue entry was silently skipped");
    CHECK(api->audio_next(NULL) == MOS_OK, "explicit next after ERROR accepted");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.state == MOS_AUDIO_PLAYBACK_STARTING &&
              strcmp(info.title, "Track Two") == 0,
          "explicit next after ERROR did not start the adjacent entry");

    /* Call/ring busy: queue controls are refused with no index/counter change. */
    mos_audio_mock_reset();
    mos_abi_bind_app("queueplayer");
    api = mos_abi_table();
    queue_fill(&q, 3, 0);
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_OK,
          "busy baseline queue");
    CHECK(api->audio_queue_start(NULL, MOS_AUDIO_SOURCE_MUSIC, 1) == MOS_OK, "busy baseline start");
    CHECK(mos_audio_mock_decoder_ack() == MOS_AUDIO_OK, "busy baseline ack");
    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_CALL, true) == MOS_AUDIO_OK,
          "call begin");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
              qi.count == 3 && qi.index == 1,
          "busy baseline queue info");
    CHECK(api->audio_next(NULL) == MOS_ERR_BUSY, "next during call not busy");
    CHECK(api->audio_prev(NULL) == MOS_ERR_BUSY, "prev during call not busy");
    CHECK(api->audio_queue_start(NULL, MOS_AUDIO_SOURCE_MUSIC, 0) == MOS_ERR_BUSY,
          "queue start during call not busy");
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_ERR_BUSY,
          "queue set during call not busy");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
              qi.index == 1 && qi.count == 3,
          "busy call mutated the queue");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.next_request == 0 && info.prev_request == 0,
          "busy call mutated queue counters");
    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_CALL, false) == MOS_AUDIO_OK,
          "call end");

    /* Remembered Music keeps its queue/index/position across Book + restore. */
    mos_audio_mock_reset();
    mos_abi_bind_app("queueplayer");
    api = mos_abi_table();
    queue_fill(&q, 3, 0);
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_OK,
          "remember baseline music queue");
    CHECK(api->audio_queue_start(NULL, MOS_AUDIO_SOURCE_MUSIC, 1) == MOS_OK,
          "remember baseline music start");
    CHECK(mos_audio_mock_decoder_ack() == MOS_AUDIO_OK, "remember baseline ack");
    CHECK(api->audio_seek_ms(NULL, 45000) == MOS_OK, "remember baseline seek");
    CHECK(api->audio_play_session(NULL, "books/ch1.mp3", "Chapter 1", MOS_AUDIO_SOURCE_BOOK,
                                  0) == MOS_OK,
          "book replaces music");
    CHECK(mos_audio_mock_decoder_ack() == MOS_AUDIO_OK, "book ack");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
              qi.source == MOS_AUDIO_SOURCE_BOOK && qi.count == 0,
          "book direct play did not clear the book queue");
    CHECK(api->audio_restore_music(NULL) == MOS_OK, "restore remembered music");
    CHECK(mos_audio_mock_decoder_ack() == MOS_AUDIO_OK, "restore ack");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_MUSIC &&
              info.state == MOS_AUDIO_PLAYBACK_PLAYING &&
              strcmp(info.title, "Track Two") == 0 && info.position_ms == 45000,
          "restored music lost queue entry/position");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
              qi.source == MOS_AUDIO_SOURCE_MUSIC && qi.count == 3 && qi.index == 1,
          "restored music lost its queue/index %u/%u", (unsigned)qi.count,
          (unsigned)qi.index);
    CHECK(api->audio_next(NULL) == MOS_OK, "restored music queue next accepted");

    /* App unload/reload does not drop the owned queue or its index. */
    mos_abi_release_app();
    mos_abi_bind_app("queueplayer");
    api = mos_abi_table();
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
              qi.source == MOS_AUDIO_SOURCE_MUSIC && qi.count == 3 && qi.index == 2,
          "queue lost across app unload: %u/%u", (unsigned)qi.count, (unsigned)qi.index);
    CHECK(api->audio_prev(NULL) == MOS_OK, "queue prev after app reload");

    /* Queue replacement changes the next target; direct play clears the queue. */
    queue_fill(&q, 2, 4);
    q.count = 4;
    snprintf(q.paths[3], sizeof(q.paths[3]), "music/four.mp3");
    snprintf(q.titles[3], sizeof(q.titles[3]), "Track Four");
    q.start_index = 0;
    CHECK(api->audio_queue_set(NULL, &q, (uint32_t)sizeof(q), MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_OK,
          "queue replacement");
    CHECK(api->audio_queue_start(NULL, MOS_AUDIO_SOURCE_MUSIC, 0) == MOS_OK, "replacement start");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
              qi.count == 4 && qi.index == 0,
          "replacement queue info");
    CHECK(api->audio_play_session(NULL, "music/one.mp3", "Single", MOS_AUDIO_SOURCE_MUSIC, 0) ==
              MOS_OK,
          "direct play replaces queue");
    queue_info_init(&qi);
    CHECK(api->audio_queue_info(NULL, &qi, (uint32_t)sizeof(qi)) == MOS_OK &&
              qi.source == MOS_AUDIO_SOURCE_MUSIC && qi.count == 0,
          "direct play did not clear the owned queue");
    session_init(&info);
    CHECK(api->audio_session_info(NULL, &info, (uint32_t)sizeof(info)) == MOS_OK &&
              info.source == MOS_AUDIO_SOURCE_MUSIC && info.next_request == 1 &&
              info.prev_request == 1,
          "accepted next/prev counters unexpected: %u/%u", (unsigned)info.next_request,
          (unsigned)info.prev_request);
    CHECK(api->audio_next(NULL) == MOS_ERR_UNSUPPORTED, "next with no owned queue");
    CHECK(api->audio_prev(NULL) == MOS_ERR_UNSUPPORTED, "prev with no owned queue");
    CHECK(api->audio_queue_start(NULL, MOS_AUDIO_SOURCE_MUSIC, 0) == MOS_ERR_INVALID,
          "queue start on an empty queue accepted");
    mos_abi_release_app();
}
