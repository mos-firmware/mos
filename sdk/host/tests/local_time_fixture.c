/* SDK-only mock clock fixture. Compile using just a copied sdk directory. */
#include "../mock_host.h"
#include <stdint.h>
int main(void) {
    struct mos_api* api = MockInit(684, 1216, 0, "en-US");
    g_mock_epoch = 1767225600LL;
    MockCheck(MockAudioDecoderAck()==MOS_ERR_INVALID &&
              MockAudioDecoderFail("idle")==MOS_ERR_INVALID,"SDK audio helpers use public error domain");
    MockCheck(api->audio_play_session(NULL,"user/music/test.mp3","Test",MOS_AUDIO_SOURCE_MUSIC,0)==MOS_OK &&
              MockAudioDecoderAck()==MOS_OK && MockAudioDecoderFail("test error")==MOS_OK,
              "SDK audio mock acknowledgement/failure remain usable");
    api->audio_stop(NULL);

    static const struct {const char* text; int32_t expected;} cases[] = {
        {"480",480},{"-300",-300},{"1000",840},{"-1000",-840},
        {"2147483647",840},{"-2147483648",-840},{"2147483648",0},
        {"-2147483649",0},{"+480",0},{" 480",0},{"480 ",0},{"480x",0},
        {"",0},{"000000000000480",480},{"0000000000000480",0},
        {"--1",0},{"0",0},{"-0",0},{"999999999999999999999999999999",0}
    };
    MockCheck(MOS_HAS_FIELD(api,local_time_snapshot) && api->local_time_snapshot &&
              (api->caps & MOS_CAP_LOCAL_TIME),"local-time capability present");
    for (unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);++i) {
        MockCheck(api->setting_set(api->host_context,"locale.tz_offset_min",cases[i].text),"offset setting stored");
        mos_local_time_snapshot_t s={0};s.struct_size=sizeof(s);s.version=MOS_LOCAL_TIME_SNAPSHOT_VERSION;
        MockCheck(api->local_time_snapshot(api->host_context,&s,sizeof(s))==MOS_OK &&
                  s.offset_min==cases[i].expected && s.utc_epoch==g_mock_epoch && s.valid,
                  "native strict-int default/clamp and UTC parity");
    }
    return MockFailures()!=0;
}
