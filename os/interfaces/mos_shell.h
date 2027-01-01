#pragma once
/* Shell contract: the UI that owns the screen when no app is in front. */
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Build the LVGL shell and show home. Call once after HAL, services and runtime. */
void mos_shell_start(void);

/* Return to home, closing the running app if any. */
void mos_shell_home(void);

/* Open an app by id (installs nothing; the app must be installed). */
bool mos_shell_open_app(const char* app_id);

void mos_shell_toast(const char* text);

/* Transient text in the status bar area (e.g. "Installing..."). NULL clears. */
void mos_shell_status(const char* text);

/* True when an app (not the shell) owns the screen. */
bool mos_shell_app_active(void);

/* ------------------------------------------------------------- overlays --
 * System-owned layer above the app container (LVGL layer top). Only the shell
 * draws here; the app ABI has no access to it, and while a call overlay is up
 * it swallows input. All entries are safe to call from any task: work is
 * posted to the "mos_ui" task. Caller strings are copied.
 */
typedef enum {
    MOS_SHELL_OVERLAY_NONE = 0,
    MOS_SHELL_OVERLAY_INCOMING_CALL = 1, /* ringing: answer / decline, times out */
    MOS_SHELL_OVERLAY_CALL = 2,          /* in call: duration, mute, speaker, hang up */
    MOS_SHELL_OVERLAY_MISSED_CALL = 3,   /* compact notice after a missed call */
} mos_shell_overlay_t;

/* Show an overlay. NULL / "" means unknown caller. Passing NONE is hide(). */
void mos_shell_overlay_show(mos_shell_overlay_t kind, const char* caller_name,
                            const char* caller_number);

/* Dismiss the overlay. A ringing call is declined, an active call is hung up;
 * audio routing, playback and the suspended app are restored either way. */
void mos_shell_overlay_hide(void);

/* Current overlay (NONE when hidden). Read-only snapshot, any task. */
mos_shell_overlay_t mos_shell_overlay_kind(void);
bool mos_shell_overlay_visible(void);

/* ---------------------------------------------------- system call events --
 * Entry point for the cellular/telephony service (W24) and for test triggers.
 * Payload is "name|number"; a bare value that starts with '+' or a digit is
 * treated as the number, anything else as the name. Thread-safe.
 */
typedef enum {
    MOS_SHELL_EVENT_TEST = 0,          /* idle -> incoming, ringing -> answer, in call -> end */
    MOS_SHELL_EVENT_CALL_INCOMING = 1, /* RING / +CLIP */
    MOS_SHELL_EVENT_CALL_ANSWERED = 2, /* call became active (incoming or outgoing) */
    MOS_SHELL_EVENT_CALL_ENDED = 3,    /* NO CARRIER / hangup */
    MOS_SHELL_EVENT_CALL_MISSED = 4,   /* ring timeout, or a missed call reported late */
} mos_shell_event_t;

void mos_shell_system_event(mos_shell_event_t kind, const char* payload);

/* ---------------------------------------------------------------- shades --
 * Two system-owned pull-down sheets, below the call overlay (a call always
 * wins) and above the app container. The shell detects the gesture itself:
 * a drag that starts in the top 90 px and travels >60 px down opens the sheet
 * for the half it started in; a tap on the left/right half of the status bar
 * opens the same sheets. Swipe up, tap outside or BACK closes. While a shade
 * is visible it takes all input; nothing reaches the app underneath.
 *
 * Threading matches the overlay API: safe from any task, work is posted to the
 * "mos_ui" task, caller strings are copied.
 */
typedef enum {
    MOS_SHELL_SHADE_NONE = 0,
    MOS_SHELL_SHADE_NOTIFICATIONS = 1, /* continue reading + notifications */
    MOS_SHELL_SHADE_CONTROLS = 2,      /* frontlight, radios, audio, sleep */
} mos_shell_shade_t;

void mos_shell_shade_show(mos_shell_shade_t kind); /* NONE = hide */
void mos_shell_shade_hide(void);
mos_shell_shade_t mos_shell_shade_kind(void); /* NONE when hidden */
bool mos_shell_shade_visible(void);

/* Post a notification into the bounded (16 entry) system ring. Any task.
 * `app_id` is shown as the source ("Reader", "system", ...); NULL is allowed.
 * The notifications shade redraws in place when it is open. */
void mos_shell_notify(const char* title, const char* body, const char* app_id);

#ifdef __cplusplus
}
#endif
