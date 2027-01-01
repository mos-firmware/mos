/* Microphone capture ABI tests (P1-04). Included by test_main.c after the
 * audio/session companions so the helpers from those files are visible. */
#include "mos_audio_microphone.h"

static void mic_info_init(mos_microphone_info_t* info) {
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    info->version = MOS_MICROPHONE_INFO_VERSION;
}

static void test_microphone(const char* sd) {
    char user_root[512];
    char expect[700];
    mos_microphone_info_t mic;
    mos_audio_session_t sess;
    mos_manifest_t manifest;
    char err[96];
    int calls;

    /* Manifest: the new permission validates and is stored in its own bit. */
    const char* mic_manifest =
        "{\"id\":\"voicenotes\",\"name\":\"Voice Notes\",\"version\":\"1.0.0\","
        "\"abiVersion\":2,\"entry\":\"app.elf\","
        "\"permissions\":[\"microphone\",\"user-write\",\"audio\"]}";
    err[0] = '\0';
    CHECK(mos_manifest_parse(mic_manifest, strlen(mic_manifest), &manifest, err,
                             sizeof(err)) == 0,
          "microphone manifest rejected: %s", err);
    CHECK((manifest.permissions &
           (MOS_PERM_MICROPHONE | MOS_PERM_USER_WRITE | MOS_PERM_AUDIO)) ==
              (MOS_PERM_MICROPHONE | MOS_PERM_USER_WRITE | MOS_PERM_AUDIO),
          "microphone permission bits: %u", manifest.permissions);
    const char* bad_manifest =
        "{\"id\":\"voicenotes\",\"name\":\"Voice Notes\",\"version\":\"1.0.0\","
        "\"abiVersion\":2,\"entry\":\"app.elf\",\"permissions\":[\"microphones\"]}";
    CHECK(mos_manifest_parse(bad_manifest, strlen(bad_manifest), &manifest, err,
                             sizeof(err)) != 0,
          "unknown microphone permission accepted");

    make_app(sd, "audionly", "[\"audio\"]");
    make_app(sd, "micnoaudio", "[\"microphone\"]");
    make_app(sd, "micread", "[\"microphone\",\"user-read\"]");
    make_app(sd, "micapp", "[\"microphone\",\"user-write\",\"audio\"]");
    mos_abi_init();
    CHECK(mos_registry_scan() > 0, "microphone apps scan failed: %d", mos_registry_count());
    CHECK(mos_registry_find("micapp") != NULL, "microphone app not registered");
    mos_user_root_path(user_root, sizeof(user_root));

    /* --- permission vs capability, separate from audio ------------------ */
    mos_audio_mock_reset();
    mos_abi_bind_app("audionly");
    const struct mos_api* api = mos_abi_table();
    CHECK((api->caps & MOS_CAP_AUDIO) != 0, "audio cap missing for audio app");
    CHECK((api->caps & MOS_CAP_MICROPHONE) == 0,
          "microphone cap advertised to an audio-only app");
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/a.wav", 0) == MOS_ERR_DENIED,
          "mic start allowed without microphone permission");
    CHECK(api->audio_mic_info(NULL, &mic, (uint32_t)sizeof(mic)) == MOS_ERR_DENIED,
          "mic info allowed without microphone permission");
    CHECK(api->audio_mic_pause(NULL, true) == MOS_ERR_DENIED,
          "mic pause allowed without microphone permission");
    CHECK(api->audio_mic_stop(NULL) == MOS_ERR_DENIED,
          "mic stop allowed without microphone permission");
    CHECK(mos_audio_mock.mic_calls == 0, "denied mic call reached the service");

    mos_abi_bind_app("micnoaudio");
    api = mos_abi_table();
    CHECK((api->caps & MOS_CAP_AUDIO) == 0, "audio cap advertised without audio permission");
    CHECK((api->caps & MOS_CAP_MICROPHONE) != 0,
          "microphone cap missing with the permission and ready service");
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/a.wav", 0) == MOS_ERR_DENIED,
          "capture allowed without user-write");
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(NULL, &mic, (uint32_t)sizeof(mic)) == MOS_OK &&
              mic.state == MOS_MICROPHONE_IDLE,
          "microphone info should need only the microphone permission");

    /* Missing/unsupported service: capability is not advertised and the
     * wrapper denies capture without reaching the service. */
    mos_audio_mock_reset();
    mos_audio_mock.capture_ready = false;
    mos_abi_bind_app("micapp");
    api = mos_abi_table();
    CHECK((api->caps & MOS_CAP_MICROPHONE) == 0,
          "microphone cap advertised without a capture-ready service");
    calls = mos_audio_mock.mic_calls;
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/a.wav", 0) == MOS_ERR_DENIED,
          "capture allowed without the advertised cap");
    CHECK(mos_audio_mock.mic_calls == calls, "denied start reached the service");
    mos_audio_mock_reset();
    mos_abi_bind_app("micapp");
    api = mos_abi_table();
    CHECK((api->caps & MOS_CAP_MICROPHONE) != 0,
          "microphone cap missing after the service became ready");

    /* Also deny when the table capability is cleared (old/limited host). */
    struct mos_api* mutable_table = mos_abi_table();
    mutable_table->caps &= ~(mos_caps_t)MOS_CAP_MICROPHONE;
    CHECK(api->audio_mic_info(NULL, &mic, (uint32_t)sizeof(mic)) == MOS_ERR_DENIED,
          "mic info allowed without MOS_CAP_MICROPHONE");
    mutable_table->caps |= MOS_CAP_MICROPHONE;

    /* --- snapshot validation: output untouched on error ----------------- */
    mic_info_init(&mic);
    mic.version = 99;
    mic.elapsed_ms = 0x1234u;
    CHECK(api->audio_mic_info(NULL, &mic, (uint32_t)sizeof(mic)) == MOS_ERR_UNSUPPORTED,
          "bad microphone snapshot version accepted");
    CHECK(mic.elapsed_ms == 0x1234u, "version error modified the snapshot buffer");
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(NULL, &mic, 8) == MOS_ERR_INVALID,
          "short microphone snapshot accepted");
    CHECK(api->audio_mic_info(NULL, NULL, (uint32_t)sizeof(mic)) == MOS_ERR_INVALID,
          "NULL microphone snapshot accepted");
    mic_info_init(&mic);
    mic.struct_size = (uint32_t)sizeof(mic) - 1;
    CHECK(api->audio_mic_info(NULL, &mic, (uint32_t)sizeof(mic)) == MOS_ERR_INVALID,
          "microphone struct_size mismatch accepted");
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(NULL, &mic, (uint32_t)sizeof(mic) + 4) == MOS_ERR_INVALID,
          "microphone out_size mismatch accepted");

    mos_audio_mock_reset();
    mos_abi_bind_app("micapp");
    api = mos_abi_table();
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(NULL, &mic, (uint32_t)sizeof(mic)) == MOS_OK,
          "idle microphone snapshot failed");
    CHECK(mic.state == MOS_MICROPHONE_IDLE && mic.elapsed_ms == 0 && mic.level == 0 &&
              mic.max_ms == MOS_MICROPHONE_MAX_MS && mic.path[0] == '\0' &&
              mic.error[0] == '\0',
          "idle snapshot fields wrong: state=%u elapsed=%u max=%u", (unsigned)mic.state,
          (unsigned)mic.elapsed_ms, (unsigned)mic.max_ms);

    /* --- path/flags validation happens before the service --------------- */
    {
        const char* bad[] = {
            "", "voicenotes/x.wav", "shared/x.wav", "sd/x.wav", "user", "user/",
            "/user/x.wav", "../x.wav", "user/../x.wav", "user/a//b.wav", "users/x.wav",
            "user/voicenotes/x.wav/..", NULL,
        };
        calls = mos_audio_mock.mic_calls;
        for (size_t i = 0; bad[i] != NULL; ++i) {
            CHECK(api->audio_mic_start(NULL, bad[i], 0) == MOS_ERR_INVALID,
                  "bad microphone path accepted: '%s'", bad[i]);
        }
        CHECK(api->audio_mic_start(NULL, "user/voicenotes/x.wav", 1) == MOS_ERR_INVALID,
              "nonzero microphone flags accepted");
        CHECK(api->audio_mic_start(NULL, NULL, 0) == MOS_ERR_INVALID,
              "NULL microphone path accepted");
        CHECK(mos_audio_mock.mic_calls == calls, "invalid start reached the service");
    }
    mos_abi_bind_app("micread");
    api = mos_abi_table();
    calls = mos_audio_mock.mic_calls;
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/x.wav", 0) == MOS_ERR_DENIED,
          "capture allowed with only user-read");
    CHECK(mos_audio_mock.mic_calls == calls, "denied path start reached the service");

    /* --- start/snapshot/pause/stop with deterministic mock checks ------- */
    mos_audio_mock_reset();
    mos_abi_bind_app("micapp");
    api = mos_abi_table();
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/note-1.wav", 0) == MOS_OK,
          "valid capture start failed");
    snprintf(expect, sizeof(expect), "%s/voicenotes/note-1.wav", user_root);
    CHECK(strcmp(mos_audio_mock.mic_path, expect) == 0,
          "capture path %s (want %s)", mos_audio_mock.mic_path, expect);
    CHECK(strcmp(mos_audio_mock.mic_owner, "micapp") == 0,
          "capture owner %s", mos_audio_mock.mic_owner);
    CHECK(mos_audio_mock.mic_active &&
              mos_audio_mock.mic_state == MOS_MICROPHONE_RECORDING,
          "capture not active/RECORDING");
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/note-2.wav", 0) == MOS_ERR_BUSY,
          "second capture while recording not BUSY");
    CHECK(api->audio_mic_pause(NULL, true) == MOS_OK, "capture pause failed");
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(NULL, &mic, (uint32_t)sizeof(mic)) == MOS_OK &&
              mic.state == MOS_MICROPHONE_PAUSED,
          "capture not PAUSED after pause");
    CHECK(api->audio_mic_pause(NULL, false) == MOS_OK, "capture resume failed");
    mos_audio_mock.mic_elapsed_ms = 2500;
    mos_audio_mock.mic_level = 777;
    mos_audio_mock.mic_flags = MOS_MICROPHONE_FLAG_MUTED;
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(NULL, &mic, (uint32_t)sizeof(mic)) == MOS_OK &&
              mic.state == MOS_MICROPHONE_RECORDING && mic.elapsed_ms == 2500 &&
              mic.level == 777 && mic.flags == MOS_MICROPHONE_FLAG_MUTED &&
              strcmp(mic.path, expect) == 0,
          "live microphone snapshot wrong: state=%u elapsed=%u level=%u",
          (unsigned)mic.state, (unsigned)mic.elapsed_ms, (unsigned)mic.level);
    CHECK(api->audio_mic_stop(NULL) == MOS_OK, "capture stop failed");
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(NULL, &mic, (uint32_t)sizeof(mic)) == MOS_OK &&
              mic.state == MOS_MICROPHONE_FINISHED && mic.elapsed_ms == 2500 &&
              mic.level == 0,
          "finished microphone snapshot wrong");
    CHECK(api->audio_mic_stop(NULL) == MOS_OK, "second capture stop was not idempotent");
    CHECK(api->audio_mic_pause(NULL, true) == MOS_ERR_INVALID,
          "pause accepted while no capture is active");

    /* --- RECORD arbitration with the playback session ------------------- */
    mos_audio_mock_reset();
    CHECK(api->audio_play_session(NULL, "music/track.mp3", "Track",
                                  MOS_AUDIO_SOURCE_MUSIC, 0) == MOS_OK,
          "music baseline for capture arbitration");
    CHECK(mos_audio_mock_decoder_ack() == MOS_AUDIO_OK, "music decoder ack");
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/note-3.wav", 0) == MOS_OK,
          "capture during playback failed");
    session_init(&sess);
    CHECK(api->audio_session_info(NULL, &sess, (uint32_t)sizeof(sess)) == MOS_OK &&
              (sess.interruptions & MOS_AUDIO_INTERRUPT_RECORD) != 0 &&
              sess.state == MOS_AUDIO_PLAYBACK_PAUSED,
          "capture did not pause playback via RECORD interruption");
    CHECK(api->audio_mic_stop(NULL) == MOS_OK, "stop after RECORD");
    session_init(&sess);
    CHECK(api->audio_session_info(NULL, &sess, (uint32_t)sizeof(sess)) == MOS_OK &&
              sess.interruptions == 0 &&
              sess.state == MOS_AUDIO_PLAYBACK_PLAYING,
          "playback did not resume after capture end");

    /* --- call/ring own the mic: capture refused BUSY -------------------- */
    mos_audio_mock_reset();
    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_CALL, true) == MOS_AUDIO_OK,
          "call begin helper");
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/note-4.wav", 0) == MOS_ERR_BUSY,
          "capture allowed while CALL owns the mic");
    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_CALL, false) == MOS_AUDIO_OK,
          "call end helper");
    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_RING, true) == MOS_AUDIO_OK,
          "ring begin helper");
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/note-4.wav", 0) == MOS_ERR_BUSY,
          "capture allowed while RING owns the mic");
    CHECK(mos_audio_mock_interrupt(MOS_AUDIO_INTERRUPT_RING, false) == MOS_AUDIO_OK,
          "ring end helper");
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/note-4.wav", 0) == MOS_OK,
          "capture not allowed after call/ring ended");
    CHECK(api->audio_mic_stop(NULL) == MOS_OK, "stop after call/ring");

    /* --- app release only stops that app's capture ---------------------- */
    mos_audio_mock_reset();
    mos_abi_bind_app("micapp");
    api = mos_abi_table();
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/note-5.wav", 0) == MOS_OK,
          "capture before app release");
    snprintf(mos_audio_mock.mic_owner, sizeof(mos_audio_mock.mic_owner), "%s",
             "another-app");
    int rel = mos_audio_mock.mic_release_stops;
    mos_abi_release_app();
    CHECK(mos_audio_mock.mic_active && mos_audio_mock.mic_release_stops == rel,
          "release stopped a capture owned by another app");
    snprintf(mos_audio_mock.mic_owner, sizeof(mos_audio_mock.mic_owner), "%s", "micapp");
    mos_abi_bind_app("micapp");
    mos_abi_release_app();
    CHECK(!mos_audio_mock.mic_active && mos_audio_mock.mic_release_stops == rel + 1 &&
              mos_audio_mock.mic_state == MOS_MICROPHONE_FINISHED,
          "app release did not finalize its capture");

    /* --- suspend stops any capture -------------------------------------- */
    mos_audio_mock_reset();
    mos_abi_bind_app("micapp");
    api = mos_abi_table();
    CHECK(api->audio_mic_start(NULL, "user/voicenotes/note-6.wav", 0) == MOS_OK,
          "capture before suspend");
    mos_audio_capture_on_suspend();
    CHECK(!mos_audio_mock.mic_active && mos_audio_mock.mic_suspend_stops == 1 &&
              mos_audio_mock.mic_state == MOS_MICROPHONE_FINISHED,
          "suspend did not finalize the capture");

    /* --- scripted service errors map honestly --------------------------- */
    mos_audio_mock_reset();
    mos_abi_bind_app("micapp");
    api = mos_abi_table();
    mos_audio_mock.mic_stop_rc = MOS_AUDIO_EIO;
    CHECK(api->audio_mic_stop(NULL) == MOS_ERR_IO, "stop EIO mapping");
    mos_audio_mock.mic_stop_rc = MOS_AUDIO_EBUSY;
    CHECK(api->audio_mic_stop(NULL) == MOS_ERR_BUSY, "stop BUSY mapping");
    mos_audio_mock.mic_stop_rc = MOS_AUDIO_OK;
    mos_audio_mock.mic_pause_rc = MOS_AUDIO_ENOTREADY;
    CHECK(api->audio_mic_pause(NULL, true) == MOS_ERR_UNSUPPORTED,
          "pause not-ready mapping");
    mos_audio_mock.mic_pause_rc = MOS_AUDIO_OK;
    struct { int service; int32_t abi; } const start_cases[] = {
        {MOS_AUDIO_ENOENT, MOS_ERR_IO},
        {MOS_AUDIO_EIO, MOS_ERR_IO},
        {MOS_AUDIO_ERR, MOS_ERR_IO},
        {MOS_AUDIO_EINVAL, MOS_ERR_INVALID},
        {MOS_AUDIO_EBUSY, MOS_ERR_BUSY},
        {MOS_AUDIO_ENOTREADY, MOS_ERR_UNSUPPORTED},
        {MOS_AUDIO_EUNSUPPORTED, MOS_ERR_UNSUPPORTED},
    };
    for (size_t i = 0; i < sizeof(start_cases) / sizeof(start_cases[0]); ++i) {
        mos_audio_mock.mic_start_rc = start_cases[i].service;
        CHECK(api->audio_mic_start(NULL, "user/voicenotes/mapped.wav", 0) ==
                  start_cases[i].abi,
              "mic start service %d mapped to the wrong code", start_cases[i].service);
    }
    mos_audio_mock.mic_start_rc = MOS_AUDIO_OK;

    /* --- old shorter table cannot see the appended fields --------------- */
    struct mos_api old = *api;
    old.struct_size = (uint32_t)offsetof(struct mos_api, audio_mic_start);
    CHECK(!MOS_HAS_FIELD(&old, audio_mic_start), "old table saw audio_mic_start");
    CHECK(!MOS_HAS_FIELD(&old, audio_mic_info), "old table saw audio_mic_info");
    CHECK(!MOS_HAS_FIELD(&old, audio_mic_pause), "old table saw audio_mic_pause");
    CHECK(!MOS_HAS_FIELD(&old, audio_mic_stop), "old table saw audio_mic_stop");
    CHECK(MOS_HAS_FIELD(api, audio_mic_start), "new table missed audio_mic_start");
    mos_abi_release_app();
}
