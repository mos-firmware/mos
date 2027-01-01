/*
 * P1-03b now-playing stage tests. Included by host_main.c so the stage can use
 * the shared find/click/pump helpers and the real LVGL objects the control
 * centre builds from shell_shade.c. All session state is seeded through the
 * fake service hooks in host_stubs.c; button clicks are sent to the actual
 * LVGL button objects, so a missing callback fails the test.
 */
static lv_obj_t* np_test_find_label(lv_obj_t* root, const char* text) {
    return find_control(root, &lv_label_class, text);
}

static bool np_test_button_clickable(lv_obj_t* top, const char* text) {
    lv_obj_t* label = np_test_find_label(top, text);
    return label != NULL && lv_obj_has_flag(lv_obj_get_parent(label), LV_OBJ_FLAG_CLICKABLE);
}

static bool np_test_click(lv_obj_t* top, const char* text) {
    lv_obj_t* label = np_test_find_label(top, text);
    if (!label) return false;
    lv_obj_t* button = lv_obj_get_parent(label);
    if (!lv_obj_has_flag(button, LV_OBJ_FLAG_CLICKABLE)) return false;
    lv_obj_send_event(button, LV_EVENT_CLICKED, NULL);
    return true;
}

static lv_obj_t* np_test_card(lv_obj_t* top) {
    lv_obj_t* stop = np_test_find_label(top, "Stop");
    if (!stop) return NULL;
    lv_obj_t* button = lv_obj_get_parent(stop);
    return button ? lv_obj_get_parent(button) : NULL;
}

static lv_obj_t* np_test_find_prefix(lv_obj_t* obj, const char* prefix) {
    if (!obj || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return NULL;
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char* text = lv_label_get_text(obj);
        if (text && strncmp(text, prefix, strlen(prefix)) == 0) return obj;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        lv_obj_t* match = np_test_find_prefix(lv_obj_get_child(obj, i), prefix);
        if (match) return match;
    }
    return NULL;
}

static bool np_test_ends_with(const char* text, const char* suffix) {
    const size_t n = strlen(text), m = strlen(suffix);
    return n >= m && memcmp(text + n - m, suffix, m) == 0;
}

static bool np_test_utf8_valid(const char* text) {
    const unsigned char* p = (const unsigned char*)text;
    while (*p) {
        uint32_t cp;
        int n;
        if (*p < 0x80) {
            ++p;
            continue;
        } else if ((*p & 0xE0) == 0xC0) {
            n = 2;
            cp = *p & 0x1F;
        } else if ((*p & 0xF0) == 0xE0) {
            n = 3;
            cp = *p & 0x0F;
        } else if ((*p & 0xF8) == 0xF0) {
            n = 4;
            cp = *p & 0x07;
        } else {
            return false;
        }
        ++p;
        for (int i = 1; i < n; ++i, ++p) {
            if ((*p & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (*p & 0x3F);
        }
        if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) || (n == 4 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
    }
    return true;
}

static int nowplaying_selftest(void) {
    int fails = 0;
    wifi_time = lv_tick_get();
    lv_tick_set_cb(wifi_tick);

    mos_shell_overlay_hide_now();
    mos_shell_shade_hide_now();
    lv_obj_clean(lv_layer_top());
    lv_obj_t* top = lv_layer_top();

    /* Missing capability: the session snapshot cannot be read. */
    host_audio_session_reset();
    host_audio_session_set_unavailable(true);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_find_label(top, "Audio service not available") != NULL &&
                        np_test_find_label(top, "Unavailable") != NULL &&
                        np_test_find_label(top, "Nothing playing") == NULL,
                    "unavailable service shows an honest unavailable card");
    fails += expect(!np_test_button_clickable(top, "Play") &&
                        !np_test_button_clickable(top, "Stop") &&
                        !np_test_button_clickable(top, "Back 30s") &&
                        !np_test_button_clickable(top, "Fwd 30s"),
                    "unavailable service disables every transport control");
    shot("nowplaying-unavailable");
    int unavailable_gets = host_audio_session_get_calls();
    wifi_advance(2500);
    fails += expect(host_audio_session_get_calls() > unavailable_gets,
                    "visible unavailable service is polled for recovery");
    host_audio_session_set_unavailable(false);
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Recovered",
                                    10000, 60000, 0, 0, NULL);
    wifi_advance(1100);
    fails += expect(np_test_button_clickable(top, "Pause"), "initial snapshot failure recovers");
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PAUSED, "Recovered",
                                    10000, 60000, MOS_AUDIO_INTERRUPT_RECORD, 0, NULL);
    wifi_advance(1100);
    fails += expect(np_test_find_label(top, "Paused (busy)") && !np_test_button_clickable(top, "Play"),
                    "recording interrupts open controls");
    int busy_refreshes = host_refresh_count();
    wifi_advance(1100);
    fails += expect(host_refresh_count() == busy_refreshes, "unchanged busy state does not repaint");
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Recovered",
                                    10000, 60000, 0, 0, NULL);
    wifi_advance(3500);
    fails += expect(np_test_button_clickable(top, "Pause") && !np_test_find_label(top, "Paused (busy)"),
                    "recording ends without overlay and restores controls");
    host_audio_session_set_unavailable(true);
    wifi_advance(1100);
    fails += expect(np_test_find_label(top, "Unavailable") != NULL, "transient failure disables controls");
    host_audio_session_set_unavailable(false);
    wifi_advance(1100);
    fails += expect(np_test_button_clickable(top, "Pause"), "transient failure recovers in place");
    mos_shell_shade_hide_now();

    /* Normal playing snapshot and real LVGL callbacks. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Chapter One",
                                    62000, 180000, 0, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_find_label(top, "Music") && np_test_find_label(top, "Playing") &&
                        np_test_find_label(top, "Chapter One") &&
                        np_test_find_label(top, "01:00 / 03:00"),
                    "playing snapshot shows source, state, title and bucketed position");
    fails += expect(np_test_button_clickable(top, "Pause") && !np_test_find_label(top, "Play"),
                    "playing enables Pause and offers no fake Play label");
    shot("nowplaying-playing");
    fails += expect(np_test_click(top, "Pause") && host_audio_session_pause_calls() == 1 &&
                        host_session_state() == MOS_AUDIO_PLAYBACK_PAUSED &&
                        np_test_find_label(top, "Paused") && np_test_button_clickable(top, "Play"),
                    "Pause button calls mos_audio_session_pause and shows Paused");
    fails += expect(np_test_click(top, "Play") && host_audio_session_resume_calls() == 1 &&
                        host_session_state() == MOS_AUDIO_PLAYBACK_PLAYING &&
                        np_test_button_clickable(top, "Pause"),
                    "Play button calls mos_audio_session_resume and shows Playing");

    /* Seek clamps at both ends and never wraps the uint32 range. */
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Chapter One",
                                    50000, 60000, 0, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_click(top, "Fwd 30s") && host_audio_session_seek_calls() == 1 &&
                        host_audio_session_last_seek() == 60000,
                    "Fwd 30s seeks forward and clamps to the duration");
    fails += expect(np_test_click(top, "Back 30s") && host_audio_session_seek_calls() == 2 &&
                        host_audio_session_last_seek() == 30000,
                    "Back 30s seeks backward by 30 s");
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Chapter One",
                                    10000, 60000, 0, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_click(top, "Back 30s") && host_audio_session_seek_calls() == 3 &&
                        host_audio_session_last_seek() == 0,
                    "Back 30s clamps at zero");
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Long",
                                    0xFFFFFF00u, 0xFFFFFFFFu, 0, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_click(top, "Fwd 30s") && host_audio_session_seek_calls() == 4 &&
                        host_audio_session_last_seek() == 0xFFFFFFFFu,
                    "Fwd 30s saturates instead of overflowing a uint32 position");

    /* Stop transitions to the observed idle state. */
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Stop me",
                                    10000, 60000, 0, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_click(top, "Stop") && host_audio_session_stop_calls() == 1 &&
                        host_session_state() == MOS_AUDIO_PLAYBACK_IDLE &&
                        np_test_find_label(top, "Idle") &&
                        !np_test_button_clickable(top, "Stop") &&
                        !np_test_button_clickable(top, "Play"),
                    "Stop button calls mos_audio_session_stop and disables transport");

    /* STARTING, ERROR, PAUSED and IDLE snapshots are all honest. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_BOOK, MOS_AUDIO_PLAYBACK_STARTING, "Dune", 0, 0, 0,
                                    0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_find_label(top, "Audiobook") && np_test_find_label(top, "Starting...") &&
                        np_test_find_label(top, "Dune") &&
                        np_test_find_label(top, "00:00 / --:--") &&
                        !np_test_button_clickable(top, "Play") &&
                        np_test_button_clickable(top, "Stop") &&
                        !np_test_button_clickable(top, "Fwd 30s"),
                    "STARTING shows the accepted book and only allows Stop");
    shot("nowplaying-starting");

    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_ERROR, "Corrupt track", 0,
                                    0, 0, 0, "File missing");
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_find_label(top, "Error") && np_test_find_label(top, "Corrupt track") &&
                        np_test_find_label(top, "File missing") &&
                        !np_test_button_clickable(top, "Play") &&
                        np_test_button_clickable(top, "Stop") &&
                        !np_test_button_clickable(top, "Fwd 30s"),
                    "ERROR shows the service error text and disables transport");
    shot("nowplaying-error");

    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PAUSED, "Saved", 25000,
                                    120000, 0, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_find_label(top, "Paused") && np_test_find_label(top, "Saved") &&
                        np_test_find_label(top, "00:20 / 02:00") &&
                        np_test_button_clickable(top, "Play") &&
                        np_test_button_clickable(top, "Stop") &&
                        np_test_button_clickable(top, "Back 30s") &&
                        np_test_button_clickable(top, "Fwd 30s"),
                    "PAUSED offers Play, Stop and both 30 s seeks");
    shot("nowplaying-paused");

    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_NONE, MOS_AUDIO_PLAYBACK_IDLE, "", 0, 0, 0, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_find_label(top, "Idle") && np_test_find_label(top, "Nothing playing") &&
                        !np_test_button_clickable(top, "Play") &&
                        !np_test_button_clickable(top, "Stop") &&
                        !np_test_button_clickable(top, "Back 30s") &&
                        !np_test_button_clickable(top, "Fwd 30s"),
                    "IDLE shows nothing playing and disables transport");
    shot("nowplaying-idle");

    /* Busy interruption is visible and disables the transport. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_BOOK, MOS_AUDIO_PLAYBACK_PAUSED, "Busy book", 10000,
                                    60000, MOS_AUDIO_INTERRUPT_CALL, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_find_label(top, "Paused (busy)") &&
                        np_test_find_label(top, "Playback interrupted") &&
                        !np_test_button_clickable(top, "Play") &&
                        !np_test_button_clickable(top, "Back 30s") &&
                        !np_test_button_clickable(top, "Fwd 30s") &&
                        np_test_button_clickable(top, "Stop"),
                    "busy interruption blocks play/seek but leaves the service's Stop available");
    shot("nowplaying-busy");
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_BOOK, MOS_AUDIO_PLAYBACK_PLAYING, "Busy book",
                                    10000, 60000, 0, 0, NULL);
    wifi_advance(1100);
    fails += expect(np_test_button_clickable(top, "Pause"), "opening during interruption recovers");

    /* Overlong UTF-8 title is truncated at a codepoint boundary with U+2026. */
    char long_title[160];
    char* wp = long_title;
    for (int i = 0; i < 12; ++i) {
        memcpy(wp, "\xe7\xac\xac\xe4\xb8\x80\xe7\xab\xa0 ", 10);
        wp += 10;
    }
    *wp = '\0';
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_BOOK, MOS_AUDIO_PLAYBACK_PLAYING, long_title, 0, 0, 0,
                                    0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    lv_obj_t* card = np_test_card(top);
    lv_obj_t* title_label = card ? np_test_find_prefix(card, "\xe7\xac\xac") : NULL;
    const char* title_text = title_label ? lv_label_get_text(title_label) : "";
    fails += expect(title_label != NULL && strcmp(title_text, long_title) != 0 &&
                        np_test_ends_with(title_text, "\xe2\x80\xa6") &&
                        np_test_utf8_valid(title_text),
                    "overlong UTF-8 title ellipsizes at a codepoint boundary");

    /* An unchanged poll must not repaint; a new 10 s position bucket must. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Steady", 12000,
                                    600000, 0, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    int gets = host_audio_session_get_calls();
    int refreshes = host_refresh_count();
    wifi_advance(1000);
    fails += expect(host_audio_session_get_calls() > gets,
                    "open control centre polls the session once per interval");
    fails += expect(host_refresh_count() == refreshes, "unchanged poll does not request a repaint");
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Steady", 16000,
                                    600000, 0, 0, NULL);
    wifi_advance(1000);
    fails += expect(host_refresh_count() == refreshes,
                    "position change inside the same 10 s bucket does not repaint");
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Steady", 26000,
                                    600000, 0, 0, NULL);
    wifi_advance(1000);
    fails += expect(host_refresh_count() > refreshes &&
                        np_test_find_label(top, "00:20 / 10:00") != NULL,
                    "position bucket change repaints the visible time");

    /* Close deletes the poll timer; reopen rearms it. */
    mos_shell_shade_hide_now();
    int closed_gets = host_audio_session_get_calls();
    wifi_advance(2500);
    fails += expect(host_audio_session_get_calls() == closed_gets,
                    "close deletes the control-centre poll timer");
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    gets = host_audio_session_get_calls();
    wifi_advance(1100);
    fails += expect(host_audio_session_get_calls() > gets, "reopen rearms the poll timer");

    /* Failing native calls keep the prior state and show an honest message. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Fails", 0, 60000, 0,
                                    0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    host_audio_session_set_control_rc(MOS_AUDIO_EIO);
    fails += expect(np_test_click(top, "Pause") && host_audio_session_pause_calls() == 1 &&
                        host_session_state() == MOS_AUDIO_PLAYBACK_PLAYING &&
                        np_test_find_label(top, "Could not control playback."),
                    "failed pause keeps playback and reports failure");
    fails += expect(np_test_click(top, "Stop") && host_audio_session_stop_calls() == 1 &&
                        host_session_state() == MOS_AUDIO_PLAYBACK_PLAYING,
                    "failed stop keeps playback running");
    fails += expect(np_test_click(top, "Fwd 30s") && host_audio_session_seek_calls() == 1 &&
                        host_session_state() == MOS_AUDIO_PLAYBACK_PLAYING,
                    "failed seek keeps playback running");
    host_audio_session_set_control_rc(0);

    /* Overlay arbitration: CALL/RING overlap, idempotence, no double resume. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Song", 0, 60000, 0,
                                    0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    wifi_advance(1100);
    mos_shell_overlay_show_now(MOS_SHELL_OVERLAY_INCOMING_CALL, "Caller", "123");
    fails += expect(host_audio_session_call_begin_calls() == 1 &&
                        host_audio_session_ring_begin_calls() == 1 &&
                        host_audio_session_interrupt_mask() ==
                            (MOS_AUDIO_INTERRUPT_CALL | MOS_AUDIO_INTERRUPT_RING),
                    "incoming call begins CALL and RING arbitration together");
    int overlay_gets = host_audio_session_get_calls();
    wifi_advance(2500);
    fails += expect(host_audio_session_get_calls() == overlay_gets,
                    "overlay stops control-centre polling while it owns the screen");
    mos_shell_overlay_show_now(MOS_SHELL_OVERLAY_INCOMING_CALL, "Caller Two", "456");
    fails += expect(host_audio_session_call_begin_calls() == 1,
                    "a caller update while ringing does not begin CALL again");
    mos_shell_overlay_show_now(MOS_SHELL_OVERLAY_CALL, "Caller Two", "456");
    fails += expect(host_audio_session_call_begin_calls() == 1 &&
                        host_audio_session_ring_end_calls() == 1 &&
                        host_audio_session_interrupt_mask() == MOS_AUDIO_INTERRUPT_CALL,
                    "answer clears RING and keeps CALL without a second begin");
    int release_gets = host_audio_session_get_calls();
    mos_shell_overlay_hide_now();
    fails += expect(host_audio_session_call_end_calls() == 1 &&
                        host_audio_session_interrupt_mask() == 0 &&
                        host_audio_session_auto_resume_calls() == 1 &&
                        host_audio_session_resume_calls() == 0 &&
                        host_legacy_audio_resume_calls() == 0,
                    "hang-up ends CALL once and resumes only through the service");
    fails += expect(host_audio_session_get_calls() > release_gets,
                    "releasing the overlay refreshes the open control centre");
    int rearmed_gets = host_audio_session_get_calls();
    wifi_advance(1100);
    fails += expect(host_audio_session_get_calls() > rearmed_gets,
                    "releasing the overlay rearms control-centre polling");

    /* A user pause during a call must survive hang-up. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Call pause", 0,
                                    60000, 0, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    mos_shell_overlay_show_now(MOS_SHELL_OVERLAY_INCOMING_CALL, "Caller", "123");
    fails += expect(host_session_state() == MOS_AUDIO_PLAYBACK_PAUSED &&
                        host_audio_session_interrupt_mask() ==
                            (MOS_AUDIO_INTERRUPT_CALL | MOS_AUDIO_INTERRUPT_RING),
                    "a call pauses playing audio under CALL/RING");
    host_audio_session_set_user_paused(true);
    fails += expect((host_audio_session_flags() & MOS_AUDIO_SESSION_FLAG_USER_PAUSED) != 0,
                    "user pause sets the service-owned USER_PAUSED flag during the call");
    mos_shell_overlay_hide_now();
    fails += expect(host_session_state() == MOS_AUDIO_PLAYBACK_PAUSED &&
                        (host_audio_session_flags() & MOS_AUDIO_SESSION_FLAG_USER_PAUSED) != 0 &&
                        host_audio_session_auto_resume_calls() == 0 &&
                        host_audio_session_resume_calls() == 0 &&
                        host_legacy_audio_resume_calls() == 0,
                    "user pause during a call stays paused after hang-up with no shell resume");

    /* Owned-queue transport (P1-03c): an old/no-queue host keeps the honest
     * caption and offers no Next/Previous controls. */
    host_audio_session_reset();
    host_audio_session_set_queue_supported(false);
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Old host",
                                    0, 60000, 0, 0, NULL);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_find_label(top, "Next") == NULL &&
                        np_test_find_label(top, "Prev") == NULL &&
                        np_test_find_label(top, "Next/Previous unsupported (no queue)") != NULL,
                    "old host shows the honest unsupported caption without fake queue controls");
    fails += expect(host_audio_session_next_calls() == 0 &&
                        host_audio_session_prev_calls() == 0,
                    "old host offered no next/prev dispatch");
    mos_shell_shade_hide_now();

    /* Queue-capable host with no queue: controls are visible but disabled. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Empty queue",
                                    0, 60000, 0, 0, NULL);
    host_audio_session_set_queue(0, 0);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_find_label(top, "Next") != NULL &&
                        np_test_find_label(top, "Prev") != NULL &&
                        !np_test_button_clickable(top, "Next") &&
                        !np_test_button_clickable(top, "Prev") &&
                        np_test_find_label(top, "No queued tracks") != NULL &&
                        !np_test_click(top, "Next") && !np_test_click(top, "Prev"),
                    "empty queue keeps Next/Previous visible, disabled and honest");
    fails += expect(host_audio_session_next_calls() == 0 &&
                        host_audio_session_prev_calls() == 0,
                    "empty queue dispatched next/prev");
    mos_shell_shade_hide_now();

    /* Queue-capable host: real Next/Previous dispatch and boundary enablement. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Queued",
                                    0, 60000, 0, 0, NULL);
    host_audio_session_set_queue(3, 1);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(np_test_button_clickable(top, "Next") &&
                        np_test_button_clickable(top, "Prev") &&
                        np_test_find_label(top, "No queued tracks") == NULL,
                    "queue-capable host enables available Next and Previous controls");
    shot("nowplaying-queue");
    fails += expect(np_test_click(top, "Next") && host_audio_session_next_calls() == 1 &&
                        host_audio_queue_index() == 2 &&
                        host_session_state() == MOS_AUDIO_PLAYBACK_STARTING &&
                        np_test_find_label(top, "Starting...") &&
                        !np_test_button_clickable(top, "Next") &&
                        np_test_button_clickable(top, "Prev"),
                    "Next calls mos_audio_session_next and shows the observed STARTING entry");
    fails += expect(np_test_click(top, "Prev") && host_audio_session_prev_calls() == 1 &&
                        host_audio_queue_index() == 1,
                    "Previous calls mos_audio_session_prev");
    fails += expect(host_audio_session_next_calls() == 1 &&
                        host_audio_session_prev_calls() == 1,
                    "Next/Previous clicked one service hook each");
    mos_shell_shade_hide_now();

    /* Queue changes are observed through the poll and update enablement. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_BOOK, MOS_AUDIO_PLAYBACK_PLAYING, "Book",
                                    0, 60000, 0, 0, NULL);
    host_audio_session_set_queue(1, 0);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(!np_test_button_clickable(top, "Next") &&
                        !np_test_button_clickable(top, "Prev") &&
                        np_test_find_label(top, "No queued tracks") == NULL,
                    "single-entry queue disables Next/Previous at both boundaries");
    host_audio_session_set_queue(2, 0);
    int queue_refreshes = host_refresh_count();
    wifi_advance(1100);
    fails += expect(np_test_button_clickable(top, "Next") &&
                        host_refresh_count() > queue_refreshes,
                    "queue change polled through the service enables Next and repaints");
    mos_shell_shade_hide_now();

    /* Busy and failed queue transitions stay honest with no queue mutation. */
    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Busy queue",
                                    0, 60000, MOS_AUDIO_INTERRUPT_CALL, 0, NULL);
    host_audio_session_set_queue(3, 1);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    fails += expect(!np_test_button_clickable(top, "Next") &&
                        !np_test_button_clickable(top, "Prev") &&
                        np_test_find_label(top, "Playback interrupted") != NULL,
                    "busy interruption disables Next/Previous");
    mos_shell_shade_hide_now();

    host_audio_session_reset();
    host_audio_session_set_snapshot(MOS_AUDIO_SOURCE_MUSIC, MOS_AUDIO_PLAYBACK_PLAYING, "Fails queue",
                                    0, 60000, 0, 0, NULL);
    host_audio_session_set_queue(3, 1);
    mos_shell_shade_show_now(MOS_SHELL_SHADE_CONTROLS);
    host_audio_session_set_control_rc(MOS_AUDIO_EIO);
    fails += expect(np_test_click(top, "Next") && host_audio_session_next_calls() == 1 &&
                        host_audio_queue_index() == 1 &&
                        np_test_find_label(top, "Could not control playback.") != NULL,
                    "failed Next keeps the queue index and reports failure");
    host_audio_session_set_control_rc(0);
    mos_shell_shade_hide_now();

    mos_shell_overlay_hide_now();
    mos_shell_shade_hide_now();
    printf("nowplaying selftest: %s\n", fails == 0 ? "ok" : "FAILED");
    return fails;
}
