#include "mos_audio_session_model.h"
#include <stdio.h>
#include <string.h>
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x); return 1; } } while (0)
int main(void) {
    mos_session_model_t m; mos_session_model_init(&m,2,60);
    CHECK(m.revision==1 && m.active.source==MOS_SESSION_NONE);
    CHECK(mos_session_model_start(&m,MOS_SESSION_MUSIC,"/sdcard/music/one.mp3","One")==0);
    CHECK(mos_session_model_position(&m,45000,120000,false)==0);
    char path[512]; strcpy(path,m.active.path);
    CHECK(mos_session_model_start(&m,MOS_SESSION_BOOK,"/sdcard/books/ch1.mp3","Chapter")==0);
    CHECK(m.music_available && m.remembered_music.position_ms==45000 && !strcmp(path,m.remembered_music.path));
    CHECK(mos_session_model_start(&m,MOS_SESSION_VOICE,"/sdcard/voice/n.wav","Note")==0);
    CHECK(m.remembered_music.position_ms==45000);
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_RING,true)==0);
    CHECK(m.active.state==MOS_SESSION_PAUSED && !m.active.user_paused);
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_CALL,true)==0);
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_RING,false)==0);
    CHECK(m.active.state==MOS_SESSION_PAUSED && m.interruptions==MOS_SESSION_CALL);
    CHECK(mos_session_model_resume(&m)==MOS_SESSION_BUSY);
    CHECK(mos_session_model_start(&m,MOS_SESSION_MUSIC,"x.mp3","X")==MOS_SESSION_BUSY);
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_RECORD,true)==MOS_SESSION_BUSY);
    CHECK(mos_session_model_route(&m,1)==MOS_SESSION_BUSY);
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_CALL,false)==0);
    CHECK(m.active.state==MOS_SESSION_PLAYING && m.active.route==2);
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_RECORD,true)==0);
    CHECK(mos_session_model_pause(&m)==0); /* User pause during interruption must win. */
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_RECORD,false)==0);
    CHECK(m.active.state==MOS_SESSION_PAUSED && m.active.user_paused);
    CHECK(mos_session_model_resume(&m)==0);
    CHECK(mos_session_model_restore_music(&m)==0);
    CHECK(m.active.source==MOS_SESSION_MUSIC && m.active.position_ms==45000 && !strcmp(path,m.active.path));
    CHECK(!m.music_available && mos_session_model_restore_music(&m)==MOS_SESSION_INVALID);
    CHECK(mos_session_model_pause(&m)==0);
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_RING,true)==0);
    uint32_t revision=m.revision; CHECK(mos_session_model_interrupt(&m,MOS_SESSION_RING,true)==0);
    CHECK(m.revision==revision);
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_RING,false)==0);
    CHECK(m.active.state==MOS_SESSION_PAUSED);
    CHECK(mos_session_model_position(&m,999999,120000,true)==0);
    CHECK(m.active.position_ms==120000 && m.active.state==MOS_SESSION_IDLE);
    CHECK(mos_session_model_resume(&m)==MOS_SESSION_INVALID);
    CHECK(mos_session_model_stop(&m)==0 && !m.active.path[0]);
    CHECK(mos_session_model_volume(&m,-1)==MOS_SESSION_INVALID);
    CHECK(mos_session_model_volume(&m,101)==MOS_SESSION_INVALID);
    CHECK(mos_session_model_route(&m,3)==MOS_SESSION_INVALID);
    CHECK(mos_session_model_interrupt(&m,3,true)==MOS_SESSION_INVALID);
    char too_long[513]; memset(too_long,'a',512); too_long[512]=0;
    CHECK(mos_session_model_start(&m,MOS_SESSION_MUSIC,too_long,"X")==MOS_SESSION_INVALID);
    CHECK(mos_session_model_start(&m,MOS_SESSION_MUSIC,"p.mp3","X")==0);
    CHECK(mos_session_model_start(&m,MOS_SESSION_BOOK,m.active.path,m.active.title)==0);
    CHECK(!strcmp(m.active.path,"p.mp3") && !strcmp(m.active.title,"X"));
    CHECK(mos_session_model_stop(&m)==0);
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_CALL,true)==0);
    CHECK(mos_session_model_start(&m,MOS_SESSION_MUSIC,"p.mp3","P")==MOS_SESSION_BUSY);
    CHECK(mos_session_model_interrupt(&m,MOS_SESSION_CALL,false)==0);
    printf("audio session model: %u checks PASS\n",checks); return 0;
}
