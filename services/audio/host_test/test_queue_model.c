/* Owned audio queue policy tests (P1-03c). The seeded P1-03a model checks stay
 * frozen in test_session_model.c; this companion covers queue bounds/ownership,
 * next/prev/EOF, remembered Music queue across Book, interruption busy,
 * VOICE single-source and direct-play/replacement rules. */
#include "mos_audio_session_model.h"
#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static void entry(mos_session_queue_entry_t* e, const char* path, const char* title) {
    memset(e, 0, sizeof(*e));
    snprintf(e->path, sizeof(e->path), "%s", path);
    snprintf(e->title, sizeof(e->title), "%s", title);
}

int main(void) {
    mos_session_model_t m;
    mos_session_queue_entry_t e[3];
    mos_session_model_init(&m, 2, 60);
    entry(&e[0], "/sdcard/music/one.mp3", "One");
    entry(&e[1], "/sdcard/music/two.mp3", "Two");
    entry(&e[2], "/sdcard/music/three.mp3", "Three");

    /* Set copies entries and the index; it does not start playback. */
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, e, 3, 0) == MOS_SESSION_OK);
    CHECK(m.music_queue.count == 3 && m.music_queue.index == 0);
    CHECK(m.active.source == MOS_SESSION_NONE);
    CHECK(strcmp(m.music_queue.entries[1].path, "/sdcard/music/two.mp3") == 0 &&
          strcmp(m.music_queue.entries[1].title, "Two") == 0);
    memset(e, 0, sizeof(e)); /* caller storage is not retained */
    CHECK(strcmp(m.music_queue.entries[0].title, "One") == 0);

    /* Queue play starts the chosen owned entry and replaces the active source. */
    CHECK(mos_session_model_queue_play(&m, MOS_SESSION_MUSIC, 0) == MOS_SESSION_OK);
    CHECK(m.active.source == MOS_SESSION_MUSIC && m.active.state == MOS_SESSION_PLAYING &&
          m.music_queue.index == 0 && strcmp(m.active.title, "One") == 0);
    CHECK(mos_session_model_next(&m) == MOS_SESSION_OK);
    CHECK(m.active.title[0] == 'T' && strcmp(m.active.title, "Two") == 0 &&
          m.music_queue.index == 1 && m.next_requests == 1);
    CHECK(mos_session_model_position(&m, 12345, 60000, false) == MOS_SESSION_OK);

    /* Book entry remembers the active Music track; the owned Music queue/index
     * stay intact across the replacement and restore. */
    entry(&e[0], "/sdcard/books/ch1.mp3", "Chapter 1");
    entry(&e[1], "/sdcard/books/ch2.mp3", "Chapter 2");
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_BOOK, e, 2, 0) == MOS_SESSION_OK);
    CHECK(mos_session_model_queue_play(&m, MOS_SESSION_BOOK, 0) == MOS_SESSION_OK);
    CHECK(m.active.source == MOS_SESSION_BOOK && m.music_available &&
          m.remembered_music.position_ms == 12345 &&
          strcmp(m.remembered_music.title, "Two") == 0);
    CHECK(m.music_queue.count == 3 && m.music_queue.index == 1);
    uint32_t rev = m.revision;
    CHECK(mos_session_model_eof_advance(&m));
    CHECK(m.active.source == MOS_SESSION_BOOK && strcmp(m.active.title, "Chapter 2") == 0 &&
          m.book_queue.index == 1 && m.revision != rev);
    CHECK(!mos_session_model_eof_advance(&m)); /* last entry: caller ends normally */
    CHECK(mos_session_model_restore_music(&m) == MOS_SESSION_OK);
    CHECK(m.active.source == MOS_SESSION_MUSIC && m.active.position_ms == 12345 &&
          strcmp(m.active.title, "Two") == 0 && !m.music_available);
    CHECK(m.music_queue.count == 3 && m.music_queue.index == 1);

    /* Explicit next/prev use the restored Music queue; boundaries are INVALID. */
    CHECK(mos_session_model_next(&m) == MOS_SESSION_OK && m.music_queue.index == 2 &&
          m.next_requests == 2 && strcmp(m.active.title, "Three") == 0);
    rev = m.revision;
    const uint32_t nexts = m.next_requests;
    const uint32_t prevs = m.prev_requests;
    CHECK(mos_session_model_next(&m) == MOS_SESSION_INVALID);
    CHECK(m.revision == rev && m.next_requests == nexts && m.prev_requests == prevs);
    CHECK(mos_session_model_prev(&m) == MOS_SESSION_OK && m.music_queue.index == 1 &&
          m.prev_requests == 1);
    CHECK(mos_session_model_prev(&m) == MOS_SESSION_OK && m.music_queue.index == 0 &&
          m.prev_requests == 2);
    CHECK(mos_session_model_prev(&m) == MOS_SESSION_INVALID);

    /* EOF advances through the owned entries without bumping next/prev
     * counters; the last entry does not advance and leaves normal end handling
     * to the caller. */
    CHECK(mos_session_model_eof_advance(&m) && m.music_queue.index == 1 &&
          strcmp(m.active.title, "Two") == 0);
    CHECK(mos_session_model_eof_advance(&m) && m.music_queue.index == 2 &&
          strcmp(m.active.title, "Three") == 0);
    CHECK(!mos_session_model_eof_advance(&m));

    /* Interruptions: queue controls are BUSY and leave index/counters alone. */
    CHECK(mos_session_model_interrupt(&m, MOS_SESSION_CALL, true) == MOS_SESSION_OK);
    rev = m.revision;
    CHECK(mos_session_model_next(&m) == MOS_SESSION_BUSY);
    CHECK(mos_session_model_prev(&m) == MOS_SESSION_BUSY);
    CHECK(mos_session_model_queue_play(&m, MOS_SESSION_MUSIC, 2) == MOS_SESSION_BUSY);
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, e, 2, 0) == MOS_SESSION_BUSY);
    CHECK(m.revision == rev && m.music_queue.count == 3 && m.music_queue.index == 2 &&
          m.next_requests == 2 && m.prev_requests == 2);
    CHECK(mos_session_model_interrupt(&m, MOS_SESSION_CALL, false) == MOS_SESSION_OK);

    /* Invalid queue inputs never partially replace the owned queue. */
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, NULL, 1, 0) == MOS_SESSION_INVALID);
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, e, MOS_SESSION_QUEUE_MAX + 1, 0) ==
          MOS_SESSION_INVALID);
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, e, 2, 2) == MOS_SESSION_INVALID);
    CHECK(m.music_queue.count == 3 && m.music_queue.index == 2);
    {
        mos_session_queue_entry_t bad;
        entry(&bad, "", "Empty");
        CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, &bad, 1, 0) ==
              MOS_SESSION_INVALID);
        memset(&bad, 0, sizeof(bad));
        bad.path[0] = 'x';
        memset(bad.path, 'a', sizeof(bad.path));
        CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, &bad, 1, 0) ==
              MOS_SESSION_INVALID);
        entry(&bad, "p.mp3", "");
        memset(bad.title, 't', sizeof(bad.title));
        CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, &bad, 1, 0) ==
              MOS_SESSION_INVALID);
        CHECK(m.music_queue.count == 3 && strcmp(m.music_queue.entries[0].title, "One") == 0);
    }

    /* Queue clear keeps the active track but removes the owned queue. */
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, NULL, 99, 0) == MOS_SESSION_INVALID);
    {
        mos_session_queue_entry_t none;
        memset(&none, 0, sizeof(none));
        CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, &none, 0, 0) == MOS_SESSION_OK);
    }
    CHECK(m.music_queue.count == 0 && m.music_queue.index == 0);
    CHECK(m.active.source == MOS_SESSION_MUSIC);
    CHECK(mos_session_model_next(&m) == MOS_SESSION_UNSUPPORTED); /* empty -> unsupported */
    CHECK(mos_session_model_prev(&m) == MOS_SESSION_UNSUPPORTED);

    /* Direct single-track start replaces that source's queue. */
    entry(&e[0], "/sdcard/music/a.mp3", "A");
    entry(&e[1], "/sdcard/music/b.mp3", "B");
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, e, 2, 0) == MOS_SESSION_OK);
    CHECK(mos_session_model_start(&m, MOS_SESSION_MUSIC, "/sdcard/music/single.mp3", "Single") ==
          MOS_SESSION_OK);
    CHECK(m.music_queue.count == 0 && strcmp(m.active.title, "Single") == 0);
    CHECK(mos_session_model_next(&m) == MOS_SESSION_UNSUPPORTED);

    /* Queue replacement then explicit start changes the next target. */
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, e, 2, 0) == MOS_SESSION_OK);
    CHECK(mos_session_model_queue_play(&m, MOS_SESSION_MUSIC, 0) == MOS_SESSION_OK);
    entry(&e[0], "/sdcard/music/c.mp3", "C");
    entry(&e[1], "/sdcard/music/d.mp3", "D");
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_MUSIC, e, 2, 1) == MOS_SESSION_OK);
    CHECK(mos_session_model_next(&m) == MOS_SESSION_INVALID); /* index already at last */
    CHECK(mos_session_model_prev(&m) == MOS_SESSION_OK &&
          strcmp(m.active.title, "C") == 0);

    /* VOICE is single-source: no owned queue, queue start unsupported, and
     * next/prev stay unsupported while Voice is active. */
    CHECK(mos_session_model_queue_set(&m, MOS_SESSION_VOICE, e, 1, 0) ==
          MOS_SESSION_UNSUPPORTED);
    CHECK(mos_session_model_queue_play(&m, MOS_SESSION_VOICE, 0) == MOS_SESSION_UNSUPPORTED);
    CHECK(mos_session_model_start(&m, MOS_SESSION_VOICE, "/sdcard/voice/n.wav", "Note") ==
          MOS_SESSION_OK);
    CHECK(mos_session_model_next(&m) == MOS_SESSION_UNSUPPORTED);
    CHECK(mos_session_model_prev(&m) == MOS_SESSION_UNSUPPORTED);

    /* Idle (no active source) has no own queue; next/prev are unsupported. */
    CHECK(mos_session_model_stop(&m) == MOS_SESSION_OK);
    CHECK(mos_session_model_next(&m) == MOS_SESSION_UNSUPPORTED);
    CHECK(mos_session_model_prev(&m) == MOS_SESSION_UNSUPPORTED);
    /* Starting Music clears a remembered Music entry; Book remembers again. */
    CHECK(mos_session_model_start(&m, MOS_SESSION_MUSIC, "/sdcard/music/m.mp3", "M") ==
          MOS_SESSION_OK);
    CHECK(mos_session_model_start(&m, MOS_SESSION_BOOK, "/sdcard/books/b.mp3", "B") ==
          MOS_SESSION_OK);
    CHECK(m.music_available);
    CHECK(mos_session_model_start(&m, MOS_SESSION_MUSIC, "/sdcard/music/n.mp3", "N") ==
          MOS_SESSION_OK);
    CHECK(!m.music_available);

    printf("audio session queue model: %u checks PASS\n", checks);
    return 0;
}
