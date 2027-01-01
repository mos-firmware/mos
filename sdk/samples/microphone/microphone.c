/* Microphone capture + canonical WAV playback sample (P1-04).
 *
 * Exercises the append-only app ABI: feature/capability checks, old-table
 * fallback, snapshot validation, foreground start/pause/stop to a public user
 * WAV path, busy/invalid paths, and Voice playback of a canonical WAV plus a
 * malformed WAV observed as ERROR. Uses only sdk/include/mos_api.h.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "mos_api.h"

static bool mic_api_ready(const struct mos_api* api) {
    if (api == NULL || api->abi_version < MOS_ABI_VERSION) return false;
    if (!MOS_HAS_FIELD(api, audio_mic_start) || !MOS_HAS_FIELD(api, audio_mic_info) ||
        !MOS_HAS_FIELD(api, audio_mic_pause) || !MOS_HAS_FIELD(api, audio_mic_stop)) {
        return false;
    }
    if ((api->caps & MOS_CAP_MICROPHONE) == 0) return false;
    return api->audio_mic_start != NULL && api->audio_mic_info != NULL &&
           api->audio_mic_pause != NULL && api->audio_mic_stop != NULL;
}

static void mic_info_init(mos_microphone_info_t* info) {
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    info->version = MOS_MICROPHONE_INFO_VERSION;
}

static void session_info_init(mos_audio_session_t* info) {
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

    CHECK(mic_api_ready(api), 2);
    struct mos_api old = *api;
    old.struct_size = (uint32_t)offsetof(struct mos_api, audio_mic_start);
    CHECK(!MOS_HAS_FIELD(&old, audio_mic_start), 3);
    CHECK(!MOS_HAS_FIELD(&old, audio_mic_info), 4);
    CHECK(!MOS_HAS_FIELD(&old, audio_mic_pause), 5);
    CHECK(!MOS_HAS_FIELD(&old, audio_mic_stop), 6);
    old = *api;
    old.caps &= ~(mos_caps_t)MOS_CAP_MICROPHONE;
    CHECK(!mic_api_ready(&old), 7);
    old = *api;
    old.audio_mic_start = NULL;
    CHECK(!mic_api_ready(&old), 8);

    void* host = api->host_context;
    mos_microphone_info_t mic;
    mic_info_init(&mic);
    mic.version = 99;
    mic.elapsed_ms = 0x1234u;
    CHECK(api->audio_mic_info(host, &mic, (uint32_t)sizeof(mic)) == MOS_ERR_UNSUPPORTED, 9);
    CHECK(mic.elapsed_ms == 0x1234u, 10);
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(host, &mic, 8) == MOS_ERR_INVALID, 11);
    CHECK(api->audio_mic_info(host, NULL, (uint32_t)sizeof(mic)) == MOS_ERR_INVALID, 12);
    mic_info_init(&mic);
    mic.struct_size = (uint32_t)sizeof(mic) - 1;
    CHECK(api->audio_mic_info(host, &mic, (uint32_t)sizeof(mic)) == MOS_ERR_INVALID, 13);

    mic_info_init(&mic);
    CHECK(api->audio_mic_info(host, &mic, (uint32_t)sizeof(mic)) == MOS_OK, 14);
    CHECK(mic.state == MOS_MICROPHONE_IDLE && mic.max_ms == MOS_MICROPHONE_MAX_MS, 15);
    const uint32_t idle_revision = mic.elapsed_ms;

    /* Bad paths/flags are rejected before any service state changes. */
    CHECK(api->audio_mic_start(host, "", 0) == MOS_ERR_INVALID, 16);
    CHECK(api->audio_mic_start(host, "user/voicenotes/note.wav", 1) == MOS_ERR_INVALID, 17);
    CHECK(api->audio_mic_pause(host, true) == MOS_ERR_INVALID, 18);

    CHECK(api->audio_mic_start(host, "user/voicenotes/mic-sample.wav", 0) == MOS_OK, 19);
    CHECK(api->audio_mic_start(host, "user/voicenotes/second.wav", 0) == MOS_ERR_BUSY, 20);
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(host, &mic, (uint32_t)sizeof(mic)) == MOS_OK, 21);
    CHECK(mic.state == MOS_MICROPHONE_RECORDING && mic.elapsed_ms > idle_revision &&
              mic.level > 0 && mic.path[0] != '\0',
          22);
    CHECK(api->audio_mic_pause(host, true) == MOS_OK, 23);
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(host, &mic, (uint32_t)sizeof(mic)) == MOS_OK &&
              mic.state == MOS_MICROPHONE_PAUSED,
          24);
    const uint32_t paused_ms = mic.elapsed_ms;
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(host, &mic, (uint32_t)sizeof(mic)) == MOS_OK &&
              mic.elapsed_ms == paused_ms,
          25);
    CHECK(api->audio_mic_pause(host, false) == MOS_OK, 26);
    CHECK(api->audio_mic_stop(host) == MOS_OK, 27);
    mic_info_init(&mic);
    CHECK(api->audio_mic_info(host, &mic, (uint32_t)sizeof(mic)) == MOS_OK &&
              mic.state == MOS_MICROPHONE_FINISHED && mic.level == 0 &&
              mic.max_ms == MOS_MICROPHONE_MAX_MS,
          28);
    CHECK(api->audio_mic_stop(host) == MOS_OK, 29); /* idempotent */
    CHECK(api->audio_mic_pause(host, false) == MOS_ERR_INVALID, 30);

    if ((api->caps & (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION)) ==
            (MOS_CAP_AUDIO | MOS_CAP_AUDIO_SESSION) &&
        MOS_HAS_FIELD(api, audio_play_session) && api->audio_play_session != NULL &&
        api->audio_session_info != NULL) {
        /* Voice playback uses the audio group/session, not the microphone cap. */
        CHECK(api->audio_play_session(host, "user/voicenotes/mic-sample.wav", "Sample",
                                      MOS_AUDIO_SOURCE_VOICE, 0) == MOS_OK,
              31);
        mos_audio_session_t sess;
        session_info_init(&sess);
        CHECK(api->audio_session_info(host, &sess, (uint32_t)sizeof(sess)) == MOS_OK &&
                  sess.source == MOS_AUDIO_SOURCE_VOICE &&
                  sess.state == MOS_AUDIO_PLAYBACK_STARTING,
              32);
        session_info_init(&sess);
        CHECK(api->audio_session_info(host, &sess, (uint32_t)sizeof(sess)) == MOS_OK &&
                  sess.state == MOS_AUDIO_PLAYBACK_PLAYING,
              33);
        CHECK(api->audio_stop(host) == MOS_OK, 34);

        /* Malformed/unsupported WAV must be observed ERROR with text. */
        CHECK(api->audio_play_session(host, "user/voicenotes/bad.wav", "Bad",
                                      MOS_AUDIO_SOURCE_VOICE, 0) == MOS_OK,
              35);
        session_info_init(&sess);
        CHECK(api->audio_session_info(host, &sess, (uint32_t)sizeof(sess)) == MOS_OK &&
                  sess.state == MOS_AUDIO_PLAYBACK_ERROR && sess.error[0] != '\0',
              36);
        CHECK(api->audio_stop(host) == MOS_OK, 37);
    }

    if (api->label != NULL && api->root != NULL) {
        mos_rect_t rect = {24, 24, api->width - 48, 64};
        api->label(host, api->root(host), rect, "Microphone/WAV API: passed");
    }
    return 0;
#undef CHECK
}
