/*
 * Mos shell — system overlays and the call interruption policy (W31).
 *
 * A system-owned layer on lv_layer_top(): above the screen (and therefore
 * above the app container) and outside the app ABI, so an app can neither draw
 * over it nor refuse it. While a call overlay is visible it is clickable and
 * full screen, which makes it swallow touches; hardware keys are routed to it
 * from shell_display.c.
 *
 * Policy, phone-style, no mixing:
 *
 *   IDLE --INCOMING--> RINGING   suspend app, pause audiobook (audio focus),
 *                                keep awake, ring + vibrate, show overlay
 *   RINGING --ANSWER--> ACTIVE   route audio to the modem, in-call bar,
 *                                app stays suspended
 *   RINGING --timeout--> IDLE    missed-call notice (decline on the modem)
 *   RINGING --DECLINE--> IDLE    restore route, resume audiobook at the saved
 *                                position, resume app, hide overlay
 *   ACTIVE  --HANGUP--> IDLE     same restore path
 *
 * The audio, telephony and vibration hooks are weak: today the flow runs and
 * logs without them, and W20/W24 link their implementations later (see
 * shell_internal.h and README.md). "Keep the audiobook playing during a call"
 * is deliberately not implemented; it plugs in at audio_focus_begin() below.
 *
 * Everything here runs on the "mos_ui" task. Public entry points are wrappers
 * in mos_shell.c that post to the shell queue from other tasks.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"

#include "mos_audio_session.h"
#include "mos_runtime.h"
#include "mos_services.h"
#include "shell_internal.h"

static const char* TAG = "mos_shell.ovl";

/* Service-owned audio arbitration (P1-03a); weak so pre-session images can
 * still run the call flow with the legacy pause/resume fallback. */
extern int mos_audio_session_interrupt(uint32_t reason, bool begin) __attribute__((weak));

/* ------------------------------------------------------------- geometry -- */

#define OV_BAR_H       168 /* in-call bar: caller + duration, buttons under   */
#define OV_NOTICE_H    116 /* missed-call bar                                 */
#define OV_BUTTON_H    96
#define OV_TOGGLE_H    60
#define OV_RING_TIMEOUT 30 /* seconds; a call nobody answers becomes missed  */

static int32_t panel_w(void) {
    int32_t w = 684, h = 0;
    mos_hal_display_size(&w, &h);
    return w;
}

static int32_t panel_h(void) {
    int32_t w = 0, h = 1216;
    mos_hal_display_size(&w, &h);
    return h;
}

/* ---------------------------------------------------------------- state -- */

typedef enum {
    CALL_IDLE = 0,
    CALL_RINGING,
    CALL_ACTIVE,
} call_state_t;

static lv_obj_t* s_layer;   /* root on lv_layer_top(), kept between overlays  */
static lv_obj_t* s_title;   /* caller line                                    */
static lv_obj_t* s_duration;
static lv_obj_t* s_mute_btn;
static lv_obj_t* s_route_btn;
static lv_group_t* s_group;

static mos_shell_overlay_t s_kind = MOS_SHELL_OVERLAY_NONE;
static call_state_t s_call = CALL_IDLE;

static char s_name[64];
static char s_number[48];

static bool s_paused_app;    /* an app was in front when the call arrived    */
static bool s_audio_focus;   /* mos_audio_focus_take(true) succeeded          */
static int s_route_saved = -1;
static bool s_muted;
static bool s_speaker;

static lv_timer_t* s_ring_timer;
static lv_timer_t* s_call_timer;
static int s_ring_ticks;
static int s_timeout_s = OV_RING_TIMEOUT;
static uint32_t s_call_started_ms;

static bool s_logged_no_audio;
static bool s_logged_no_vibrate;

static void layer_delete_cb(lv_event_t* e);

/* --------------------------------------------------------------- helpers -- */

static void hairline(lv_obj_t* parent, int32_t y) {
    lv_obj_t* line = mos_obj(parent);
    lv_obj_set_pos(line, 0, y);
    lv_obj_set_size(line, panel_w(), 1);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
}

static void focus_style(lv_obj_t* obj) {
    /* Keypad focus in 1-bit: a 3 px ink outline with a 4 px white gap, so it
     * reads on both the white and the inverted (primary) button. */
    lv_obj_set_style_outline_width(obj, 3, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(obj, 4, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(obj, lv_color_black(), LV_STATE_FOCUSED);
    lv_obj_set_style_outline_opa(obj, LV_OPA_COVER, LV_STATE_FOCUSED);
}

static lv_obj_t* ov_button(lv_obj_t* parent, const char* text, int32_t x, int32_t y, int32_t w,
                           int32_t h, bool filled, lv_event_cb_t cb, void* user) {
    lv_obj_t* b = mos_obj(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    mos_card_style(b, MOS_TILE_R, 1);
    if (filled) lv_obj_set_style_bg_color(b, lv_color_black(), 0);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    focus_style(b);

    lv_obj_t* l = mos_label(b, text, mos_font_body());
    if (filled) lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);

    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    return b;
}

static void paint_toggle(lv_obj_t* button, bool on) {
    if (!button) return;
    lv_obj_set_style_bg_color(button, on ? lv_color_black() : lv_color_white(), 0);
    lv_obj_t* label = lv_obj_get_child(button, 0);
    if (label) lv_obj_set_style_text_color(label, on ? lv_color_white() : lv_color_black(), 0);
}

/* Deletes the overlay body but keeps the layer object for the next overlay. */
static void layer_clear(void) {
    if (!s_layer) return;
    lv_obj_clean(s_layer);
    s_title = NULL;
    s_duration = NULL;
    s_mute_btn = NULL;
    s_route_btn = NULL;
}

/* (Re)creates the layer with the size and background this overlay needs. */
static void layer_prepare(mos_shell_overlay_t kind) {
    const int32_t w = panel_w();
    const int32_t h = panel_h();

    if (!s_layer) {
        s_layer = mos_obj(lv_layer_top());
        lv_obj_add_flag(s_layer, LV_OBJ_FLAG_CLICKABLE);
        /* Defensive: if anything ever deletes layer_top's children (a host
         * harness does), do not keep a dangling pointer. */
        lv_obj_add_event_cb(s_layer, layer_delete_cb, LV_EVENT_DELETE, NULL);
    }
    lv_obj_move_foreground(s_layer);
    lv_obj_clear_flag(s_layer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_radius(s_layer, 0, 0);
    lv_obj_set_style_border_width(s_layer, 0, 0);
    lv_obj_set_style_pad_all(s_layer, 0, 0);

    layer_clear();

    switch (kind) {
        case MOS_SHELL_OVERLAY_INCOMING_CALL:
            /* Full takeover: paper over whatever was running. */
            lv_obj_set_pos(s_layer, 0, 0);
            lv_obj_set_size(s_layer, w, h);
            lv_obj_set_style_bg_color(s_layer, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(s_layer, LV_OPA_COVER, 0);
            break;
        case MOS_SHELL_OVERLAY_CALL:
            /* Transparent full screen (swallows touches) with an ink bar. */
            lv_obj_set_pos(s_layer, 0, 0);
            lv_obj_set_size(s_layer, w, h);
            lv_obj_set_style_bg_opa(s_layer, LV_OPA_TRANSP, 0);
            break;
        case MOS_SHELL_OVERLAY_MISSED_CALL:
            /* Compact notice: the app stays usable underneath. */
            lv_obj_set_pos(s_layer, 0, 0);
            lv_obj_set_size(s_layer, w, OV_NOTICE_H);
            lv_obj_set_style_bg_color(s_layer, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(s_layer, LV_OPA_COVER, 0);
            break;
        default:
            lv_obj_set_size(s_layer, w, h);
            lv_obj_set_style_bg_opa(s_layer, LV_OPA_TRANSP, 0);
            break;
    }
    s_kind = kind;
    mos_shell_shade_overlay_active_changed(
        kind == MOS_SHELL_OVERLAY_INCOMING_CALL || kind == MOS_SHELL_OVERLAY_CALL);
}

static const char* caller_line(void) {
    if (s_name[0]) return s_name;
    if (s_number[0]) return s_number;
    return "Unknown caller";
}

/* ---------------------------------------------------------- audio hooks -- */

static void vibrate(uint32_t ms) {
    if (mos_hal_vibrate) {
        mos_hal_vibrate(ms);
        return;
    }
    if (!s_logged_no_vibrate) {
        ESP_LOGW(TAG, "no mos_hal_vibrate() yet; vibration skipped");
        s_logged_no_vibrate = true;
    }
}

static void audio_focus_begin(void) {
    /* Out of scope today: "keep the audiobook playing during a call" would be
     * a setting checked here that skips this call but still shows the overlay. */
    if (mos_audio_session_interrupt) {
        /* Service-owned arbitration: PAUSED without setting USER_PAUSED, and
         * CALL/RING overlap + resume policy stay in the audio service. */
        const int rc = mos_audio_session_interrupt(MOS_AUDIO_INTERRUPT_CALL, true);
        s_audio_focus = (rc == MOS_AUDIO_OK);
        if (s_audio_focus) {
            ESP_LOGI(TAG, "audio focus: CALL interruption begun (service-owned pause)");
        } else {
            ESP_LOGW(TAG, "audio focus: CALL interruption failed (rc=%d)", rc);
        }
        return;
    }
    if (!mos_audio_pause) {
        if (!s_logged_no_audio) {
            ESP_LOGW(TAG, "no audio service yet (W20); audiobook pause is a no-op");
            s_logged_no_audio = true;
        }
        s_audio_focus = false;
        return;
    }
    /* Legacy fallback only when the session hooks are absent. W20 returns 0
     * only when a file was playing; EINVAL means there was nothing to pause,
     * so there is nothing to resume on hangup either. */
    const int rc = mos_audio_pause();
    s_audio_focus = (rc == 0);
    if (rc == 0) {
        ESP_LOGI(TAG, "audio focus: audiobook paused, position kept");
    } else {
        ESP_LOGI(TAG, "audio focus: nothing playing to pause (rc=%d)", rc);
    }
}

static void audio_focus_end(void) {
    if (!s_audio_focus) return;
    if (mos_audio_session_interrupt) {
        /* The service decides whether playback resumes (it honors USER_PAUSED
         * and any remaining RING reason); the shell never restarts playback. */
        const int rc = mos_audio_session_interrupt(MOS_AUDIO_INTERRUPT_CALL, false);
        ESP_LOGI(TAG, "audio focus: CALL interruption ended (rc=%d, service-owned resume)", rc);
        s_audio_focus = false;
        return;
    }
    if (mos_audio_resume) {
        const int rc = mos_audio_resume();
        ESP_LOGI(TAG, "audio focus released; audiobook resumed at the saved position (rc=%d)", rc);
    }
    s_audio_focus = false;
}

static void ring_start(void) {
    if (mos_audio_ring_start) {
        const int rc = mos_audio_ring_start();
        if (rc != 0) ESP_LOGW(TAG, "ringtone start failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "ringing: no ringtone hook yet (W20), overlay only");
    }
    vibrate(400);
}

static void ring_stop(void) {
    if (mos_audio_ring_stop) mos_audio_ring_stop();
}

static void route_to_modem(void) {
    s_route_saved = MOS_SHELL_AMP_BT; /* the only source before a call */
    if (mos_audio_amp_source) {
        const int rc = mos_audio_amp_source(MOS_SHELL_AMP_CELLULAR);
        ESP_LOGI(TAG, "amp source bt -> cellular (P06/ES8311), rc=%d", rc);
    } else {
        ESP_LOGW(TAG, "no mos_audio_amp_source() yet (W20/W24); route unchanged");
    }
}

static void route_restore(void) {
    if (s_route_saved < 0) return;
    if (mos_audio_amp_source) {
        const int rc = mos_audio_amp_source(s_route_saved);
        ESP_LOGI(TAG, "amp source restored to %d (bt chip), rc=%d", s_route_saved, rc);
    }
    s_route_saved = -1;
}

static void telephony_answer(void) {
    if (mos_telephony_answer) {
        if (!mos_telephony_answer()) ESP_LOGW(TAG, "telephony answer refused");
    } else {
        ESP_LOGI(TAG, "answer: no telephony hook yet (W24), local state only");
    }
}

static void telephony_reject(void) {
    if (mos_telephony_decline) {
        mos_telephony_decline();
    } else {
        ESP_LOGI(TAG, "reject: no telephony hook yet (W24), local state only");
    }
}

static void telephony_hangup(void) {
    if (mos_telephony_hangup) {
        mos_telephony_hangup();
    } else {
        ESP_LOGI(TAG, "hangup: no telephony hook yet (W24), local state only");
    }
}

/* -------------------------------------------------------- app suspension -- */

static void app_suspend(void) {
    s_paused_app = mos_shell_app_active();
    mos_runtime_suspend(); /* runtime calls mos_app_pause() when present */
    ESP_LOGI(TAG, "app suspended (%s)", s_paused_app ? "foreground app" : "home/settings");
}

static void app_resume(void) {
    if (!s_paused_app) return;
    mos_runtime_resume();
    s_paused_app = false;
    ESP_LOGI(TAG, "app resumed");
}

/* ------------------------------------------------------------- overlays -- */

static void incoming_decline_cb(lv_event_t* e);
static void incoming_answer_cb(lv_event_t* e);
static void call_end_cb(lv_event_t* e);
static void call_mute_cb(lv_event_t* e);
static void call_route_cb(lv_event_t* e);
static void notice_dismiss_cb(lv_event_t* e);

static void show_incoming(void) {
    const int32_t w = panel_w();
    const int32_t h = panel_h();

    layer_prepare(MOS_SHELL_OVERLAY_INCOMING_CALL);

    lv_obj_t* cap = mos_label(s_layer, "INCOMING CALL", mos_font_caption());
    lv_obj_set_pos(cap, MOS_MARGIN, 56);
    hairline(s_layer, 104);

    s_title = mos_label(s_layer, caller_line(), mos_font_title());
    lv_obj_set_pos(s_title, MOS_MARGIN, 300);
    lv_obj_set_width(s_title, w - 2 * MOS_MARGIN);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_MODE_DOTS);

    if (s_name[0] && s_number[0]) {
        lv_obj_t* number = mos_label(s_layer, s_number, mos_font_body());
        lv_obj_set_pos(number, MOS_MARGIN, 360);
        lv_obj_set_width(number, w - 2 * MOS_MARGIN);
        lv_obj_set_style_text_align(number, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(number, LV_LABEL_LONG_MODE_DOTS);
    }

    lv_obj_t* hint = mos_label(s_layer, "Ringing", mos_font_caption());
    lv_obj_set_pos(hint, MOS_MARGIN, 424);
    lv_obj_set_width(hint, w - 2 * MOS_MARGIN);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);

    const int32_t bw = 250, gap = 40;
    const int32_t x0 = (w - (2 * bw + gap)) / 2;
    const int32_t by = h - 280;

    lv_obj_t* decline =
        ov_button(s_layer, "Decline", x0, by, bw, OV_BUTTON_H, false, incoming_decline_cb, NULL);
    lv_obj_t* answer =
        ov_button(s_layer, "Answer", x0 + bw + gap, by, bw, OV_BUTTON_H, true, incoming_answer_cb, NULL);

    if (s_group) {
        lv_group_remove_all_objs(s_group);
        lv_group_add_obj(s_group, decline);
        lv_group_add_obj(s_group, answer);
        lv_group_focus_obj(answer);
    }
    mos_input_set_keypad_group(s_group);
    mos_display_request_transition();
    ESP_LOGI(TAG, "overlay: incoming call from %s", caller_line());
}

static void update_incoming_caller(void) {
    if (s_kind != MOS_SHELL_OVERLAY_INCOMING_CALL) return;
    /* A late +CLIP can add the number (or the name) after RING; rebuilding is
     * simpler than juggling optional labels and cheap at one call setup. */
    show_incoming();
}

static void show_call(void) {
    const int32_t w = panel_w();

    layer_prepare(MOS_SHELL_OVERLAY_CALL);

    lv_obj_t* bar = mos_obj(s_layer);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, w, OV_BAR_H);
    lv_obj_set_style_bg_color(bar, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_add_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    hairline(bar, OV_BAR_H - 1);

    s_title = mos_label(bar, caller_line(), mos_font_body());
    lv_obj_set_pos(s_title, MOS_MARGIN, 18);
    lv_obj_set_width(s_title, 330);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_MODE_DOTS);

    if (s_name[0] && s_number[0]) {
        lv_obj_t* number = mos_label(bar, s_number, mos_font_caption());
        lv_obj_set_pos(number, MOS_MARGIN, 58);
        lv_obj_set_width(number, 330);
        lv_label_set_long_mode(number, LV_LABEL_LONG_MODE_DOTS);
    }

    s_duration = mos_label(bar, "00:00", mos_font_title());
    lv_obj_align(s_duration, LV_ALIGN_TOP_RIGHT, -MOS_MARGIN, 12);

    const int32_t by = 92, bh = OV_TOGGLE_H;
    const int32_t bw = 188, gap = 16;
    s_mute_btn = ov_button(bar, "Mute", MOS_MARGIN, by, bw, bh, s_muted, call_mute_cb, NULL);
    s_route_btn =
        ov_button(bar, "Speaker", MOS_MARGIN + bw + gap, by, bw, bh, s_speaker, call_route_cb, NULL);
    lv_obj_t* end = ov_button(bar, "End call", MOS_MARGIN + 2 * (bw + gap), by, 212, bh, true,
                              call_end_cb, NULL);

    if (s_group) {
        lv_group_remove_all_objs(s_group);
        lv_group_add_obj(s_group, s_mute_btn);
        lv_group_add_obj(s_group, s_route_btn);
        lv_group_add_obj(s_group, end);
        lv_group_focus_obj(end);
    }
    mos_input_set_keypad_group(s_group);
    mos_display_request_transition();
    ESP_LOGI(TAG, "overlay: in call with %s", caller_line());
}

static void update_duration(void) {
    if (!s_duration) return;
    const uint32_t ms = (uint32_t)(lv_tick_get() - s_call_started_ms);
    char text[16];
    snprintf(text, sizeof(text), "%02u:%02u", (unsigned)(ms / 60000u), (unsigned)((ms / 1000u) % 60u));
    if (strcmp(lv_label_get_text(s_duration), text) != 0) lv_label_set_text(s_duration, text);
}

static void show_notice(void) {
    const int32_t w = panel_w();

    layer_prepare(MOS_SHELL_OVERLAY_MISSED_CALL);

    char when[8] = "--:--";
    int64_t now = mos_svc_time();
    if (now > 0) {
        time_t t = (time_t)now;
        struct tm local;
        if (localtime_r(&t, &local)) strftime(when, sizeof(when), "%H:%M", &local);
    }

    char caption[40];
    snprintf(caption, sizeof(caption), "MISSED CALL  \xe2\x80\xa2  %s", when);
    lv_obj_t* cap = mos_label(s_layer, caption, mos_font_caption());
    lv_obj_set_pos(cap, MOS_MARGIN, 14);

    char detail[128];
    if (s_name[0] && s_number[0]) {
        snprintf(detail, sizeof(detail), "%s  \xe2\x80\xa2  %s", s_name, s_number);
    } else {
        snprintf(detail, sizeof(detail), "%s", caller_line());
    }

    lv_obj_t* body = mos_label(s_layer, detail, mos_font_body());
    lv_obj_set_pos(body, MOS_MARGIN, 50);
    lv_obj_set_width(body, w - 2 * MOS_MARGIN - 168);
    lv_label_set_long_mode(body, LV_LABEL_LONG_MODE_CLIP);

    lv_obj_t* dismiss =
        ov_button(s_layer, "Dismiss", w - MOS_MARGIN - 132, 26, 132, 64, false, notice_dismiss_cb, NULL);
    (void)dismiss;

    hairline(s_layer, OV_NOTICE_H - 1);

    /* The notice is informative only: BACK dismisses it, everything else keeps
     * reaching the app, including key navigation. */
    if (s_group) lv_group_remove_all_objs(s_group);
    mos_input_set_keypad_group(NULL); /* app group, or an open shade (W34) */
    mos_display_request_transition();
    ESP_LOGI(TAG, "overlay: missed call from %s", caller_line());
}

static void overlay_hide_ui(void) {
    if (!s_layer) {
        s_kind = MOS_SHELL_OVERLAY_NONE;
        mos_shell_shade_overlay_active_changed(false);
        return;
    }
    lv_obj_add_flag(s_layer, LV_OBJ_FLAG_HIDDEN);
    layer_clear();
    if (s_group) lv_group_remove_all_objs(s_group);
    mos_input_set_keypad_group(NULL); /* app group, or an open shade (W34) */
    s_kind = MOS_SHELL_OVERLAY_NONE;
    mos_shell_shade_overlay_active_changed(false);
    mos_display_request_transition();
}

/* ------------------------------------------------------------ call policy -- */

static void stop_timers(void) {
    if (s_ring_timer) {
        lv_timer_delete(s_ring_timer);
        s_ring_timer = NULL;
    }
    if (s_call_timer) {
        lv_timer_delete(s_call_timer);
        s_call_timer = NULL;
    }
}

static void call_end(bool missed);
static void call_answer(void);

static void ring_tick_cb(lv_timer_t* timer) {
    (void)timer;
    if (s_call != CALL_RINGING) return;
    s_ring_ticks++;
    if ((s_ring_ticks % 2) == 0) vibrate(300); /* buzz twice per 2 s, no redraw */
    if (s_ring_ticks >= s_timeout_s) {
        ESP_LOGI(TAG, "no answer after %d s", s_timeout_s);
        call_end(true);
    }
}

static void call_tick_cb(lv_timer_t* timer) {
    (void)timer;
    if (s_call != CALL_ACTIVE) return;
    update_duration();
}

static void set_caller(const char* name, const char* number) {
    snprintf(s_name, sizeof(s_name), "%s", name ? name : "");
    snprintf(s_number, sizeof(s_number), "%s", number ? number : "");
}

static int ring_timeout_setting(void) {
    int32_t v = mos_svc_settings_get_int("telephony.ring_timeout_s", OV_RING_TIMEOUT);
    if (v < 5) v = 5;
    if (v > 120) v = 120;
    return (int)v;
}

static void call_incoming(const char* name, const char* number) {
    if (s_call == CALL_ACTIVE) {
        ESP_LOGW(TAG, "incoming call ignored while another call is active");
        return;
    }
    set_caller(name, number);

    if (s_call == CALL_RINGING) {
        ESP_LOGI(TAG, "caller update: %s", caller_line());
        update_incoming_caller();
        return;
    }

    mos_screen_wake();
    s_call = CALL_RINGING;
    s_ring_ticks = 0;
    s_timeout_s = ring_timeout_setting();

    app_suspend();
    audio_focus_begin();
    mos_hal_keep_awake(true);
    ring_start();
    show_incoming();

    if (!s_ring_timer) s_ring_timer = lv_timer_create(ring_tick_cb, 1000, NULL);
    ESP_LOGI(TAG, "call state idle -> ringing");
}

static void call_begin_active(void) {
    mos_screen_wake();
    /* Outgoing call answered, or CALL_ANSWERED arriving with no ringing phase. */
    s_call = CALL_ACTIVE;
    app_suspend();
    audio_focus_begin();
    mos_hal_keep_awake(true);
    route_to_modem();
    s_call_started_ms = lv_tick_get();
    s_muted = false;
    s_speaker = false;
    show_call();
    if (!s_call_timer) s_call_timer = lv_timer_create(call_tick_cb, 1000, NULL);
    ESP_LOGI(TAG, "call state idle -> active (outgoing/answered)");
}

static void call_answer(void) {
    if (s_call == CALL_ACTIVE) return;
    if (s_call != CALL_RINGING) {
        ESP_LOGW(TAG, "answer with no ringing call");
        return;
    }
    stop_timers();
    ring_stop();

    telephony_answer();
    route_to_modem();
    s_call = CALL_ACTIVE;
    s_call_started_ms = lv_tick_get();
    s_muted = false;
    s_speaker = false;
    show_call();
    if (!s_call_timer) s_call_timer = lv_timer_create(call_tick_cb, 1000, NULL);
    ESP_LOGI(TAG, "call state ringing -> active");
}

static void call_end(bool missed) {
    if (s_call == CALL_IDLE) {
        if (missed) show_notice();
        return;
    }

    const bool was_active = (s_call == CALL_ACTIVE);
    s_call = CALL_IDLE;
    stop_timers();
    ring_stop();

    if (was_active) {
        telephony_hangup();
        route_restore();
    } else {
        /* Decline and ring timeout both reject on the modem, so +CLCC clears. */
        telephony_reject();
    }

    audio_focus_end();
    app_resume();
    mos_hal_keep_awake(false);

    if (missed) {
        show_notice();
    } else {
        overlay_hide_ui();
    }
    ESP_LOGI(TAG, "call state %s -> idle (%s)", was_active ? "active" : "ringing",
             missed ? "missed" : "ended");
}

/* ------------------------------------------------------------- callbacks -- */

static void incoming_answer_cb(lv_event_t* e) {
    (void)e;
    call_answer();
}

static void incoming_decline_cb(lv_event_t* e) {
    (void)e;
    call_end(false);
}

static void call_end_cb(lv_event_t* e) {
    (void)e;
    call_end(false);
}

static void call_mute_cb(lv_event_t* e) {
    (void)e;
    s_muted = !s_muted;
    if (mos_audio_call_mute) {
        mos_audio_call_mute(s_muted);
    } else {
        ESP_LOGI(TAG, "mute %d: no audio hook yet (W20)", (int)s_muted);
    }
    paint_toggle(s_mute_btn, s_muted);
}

static void call_route_cb(lv_event_t* e) {
    (void)e;
    s_speaker = !s_speaker;
    if (mos_audio_call_speaker) {
        mos_audio_call_speaker(s_speaker);
    } else {
        ESP_LOGI(TAG, "speaker %d: no audio hook yet (W20)", (int)s_speaker);
    }
    paint_toggle(s_route_btn, s_speaker);
}

static void notice_dismiss_cb(lv_event_t* e) {
    (void)e;
    overlay_hide_ui();
}

/* --------------------------------------------------------------- events -- */

static void parse_caller(const char* payload, char* name, size_t name_cap, char* number,
                         size_t number_cap) {
    name[0] = '\0';
    number[0] = '\0';
    if (!payload || !payload[0]) return;

    const char* bar = strchr(payload, '|');
    if (bar) {
        size_t n = (size_t)(bar - payload);
        if (n >= name_cap) n = name_cap - 1;
        memcpy(name, payload, n);
        name[n] = '\0';
        const char* num = bar + 1;
        while (*num == ' ') num++;
        snprintf(number, number_cap, "%s", num);
        return;
    }

    const bool looks_like_number = payload[0] == '+' || (payload[0] >= '0' && payload[0] <= '9');
    if (looks_like_number) {
        snprintf(number, number_cap, "%s", payload);
    } else {
        snprintf(name, name_cap, "%s", payload);
    }
}

void mos_shell_overlay_on_event(mos_shell_event_t kind, const char* payload) {
    char name[64], number[48];
    parse_caller(payload, name, sizeof(name), number, sizeof(number));

    switch (kind) {
        case MOS_SHELL_EVENT_TEST:
            if (s_call == CALL_IDLE) {
                if (!name[0] && !number[0]) {
                    snprintf(name, sizeof(name), "Test Caller");
                    snprintf(number, sizeof(number), "+1 555 0100");
                }
                call_incoming(name, number);
            } else if (s_call == CALL_RINGING) {
                call_answer();
            } else {
                call_end(false);
            }
            break;
        case MOS_SHELL_EVENT_CALL_INCOMING:
            call_incoming(name, number);
            break;
        case MOS_SHELL_EVENT_CALL_ANSWERED:
            if (s_call == CALL_RINGING) {
                call_answer();
            } else if (s_call == CALL_IDLE) {
                set_caller(name, number);
                call_begin_active();
            }
            break;
        case MOS_SHELL_EVENT_CALL_ENDED:
            call_end(false);
            break;
        case MOS_SHELL_EVENT_CALL_MISSED:
            if (s_call == CALL_RINGING) {
                call_end(true);
            } else if (s_call == CALL_IDLE) {
                set_caller(name, number);
                show_notice();
            } else {
                call_end(true);
            }
            break;
        default:
            break;
    }
}

void mos_shell_overlay_show_now(mos_shell_overlay_t kind, const char* name, const char* number) {
    switch (kind) {
        case MOS_SHELL_OVERLAY_INCOMING_CALL:
            call_incoming(name, number);
            break;
        case MOS_SHELL_OVERLAY_CALL:
            if (s_call == CALL_RINGING) {
                call_answer();
            } else if (s_call == CALL_IDLE) {
                set_caller(name, number);
                call_begin_active();
            } else {
                set_caller(name, number);
                if (s_title) lv_label_set_text(s_title, caller_line());
            }
            break;
        case MOS_SHELL_OVERLAY_MISSED_CALL:
            set_caller(name, number);
            if (s_call != CALL_IDLE) call_end(true);
            else show_notice();
            break;
        case MOS_SHELL_OVERLAY_NONE:
        default:
            mos_shell_overlay_hide_now();
            break;
    }
}

void mos_shell_overlay_hide_now(void) {
    if (s_call == CALL_ACTIVE) {
        call_end(false);
        return;
    }
    if (s_call == CALL_RINGING) {
        call_end(false);
        return;
    }
    overlay_hide_ui();
}

/* ---------------------------------------------------------------- input -- */

bool mos_shell_overlay_captures_input(void) {
    return s_kind == MOS_SHELL_OVERLAY_INCOMING_CALL || s_kind == MOS_SHELL_OVERLAY_CALL;
}

/* Called from the UI task's input poll. Returns true when the overlay took the
 * key. Ringing/in-call swallow everything; the missed-call notice only takes
 * BACK (dismiss), so the app underneath stays usable. */
bool mos_shell_overlay_handle_key(mos_hal_key_id_t id) {
    if (!s_layer || s_kind == MOS_SHELL_OVERLAY_NONE) return false;

    if (s_kind == MOS_SHELL_OVERLAY_MISSED_CALL) {
        if (id == MOS_HAL_KEY_BACK) {
            overlay_hide_ui();
            return true;
        }
        return false;
    }

    switch (id) {
        case MOS_HAL_KEY_BACK:
            if (s_kind == MOS_SHELL_OVERLAY_INCOMING_CALL) {
                ESP_LOGI(TAG, "BACK while ringing: decline");
                call_end(false);
            }
            return true; /* in call: swallow; only End hangs up */
        case MOS_HAL_KEY_HOME:
            return true; /* a call owns the screen; HOME cannot dismiss it */
        case MOS_HAL_KEY_UP:
            mos_input_push_key(LV_KEY_UP);
            return true;
        case MOS_HAL_KEY_DOWN:
            mos_input_push_key(LV_KEY_DOWN);
            return true;
        default:
            return true;
    }
}

/* ----------------------------------------------------------------- init -- */

static void layer_delete_cb(lv_event_t* e) {
    if (lv_event_get_target(e) != s_layer) return;
    s_layer = NULL;
    s_title = NULL;
    s_duration = NULL;
    s_mute_btn = NULL;
    s_route_btn = NULL;
    s_kind = MOS_SHELL_OVERLAY_NONE;
    mos_shell_shade_overlay_active_changed(false);
}

#if defined(MOS_SHELL_CALL_TEST)
static void selftest_cb(lv_timer_t* timer) {
    lv_timer_delete(timer);
    ESP_LOGI(TAG, "MOS_SHELL_CALL_TEST: simulating an incoming call");
    mos_shell_overlay_on_event(MOS_SHELL_EVENT_TEST, "Test Caller|+1 555 0100");
}
#endif

void mos_shell_overlay_init(void) {
    if (!s_group) s_group = lv_group_create();
#if defined(MOS_SHELL_CALL_TEST)
    lv_timer_create(selftest_cb, 8000, NULL);
#endif
}

/* Public getters live here as well: they touch no LVGL state, so any task can
 * read them without the defers-to-the-UI-task dance. */
mos_shell_overlay_t mos_shell_overlay_kind(void) { return s_kind; }
bool mos_shell_overlay_visible(void) { return s_kind != MOS_SHELL_OVERLAY_NONE; }
