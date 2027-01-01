#pragma once
/* Typed public intents host service (P1-05).
 *
 * App side (public ABI): struct mos_api fields intent_submit/status/take/
 * finish declared in sdk/include/mos_api.h and gated by MOS_CAP_INTENTS.
 * The runtime owns one bounded in-flight request and copies every payload and
 * result; no caller pointers, callbacks or LVGL types live here.
 *
 * Native side (this header): native Reader/shell submit through
 * mos_intents_submit_native(); the shell UI pump routes a queued request with
 * mos_intents_dispatch() after the submitting callback has returned. Handler
 * capability comes from validated optional manifest declarations ("intents")
 * plus fixed first-party ownership per action. No fixed owner id is advertised
 * as a handler unless its installed manifest declares the action.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_INTENT_DISPATCH_VERSION 1u
#define MOS_INTENT_APP_ID_MAX 47

/* Runtime boot: initialize the bounded intent store/mutex. Safe to call more
 * than once; mos_intents_reset() clears state (tests/boot). */
bool mos_intents_init(void);
bool mos_intents_ready(void);
void mos_intents_reset(void);

/* Manifest action names ("open-daily-note", "open-path", "open-book",
 * "attach-voice-note", "lookup-word", "create-flashcard-draft", "open-file",
 * "dial", "open-sms-thread", "edit-note", "edit-daily-note") map to action ids
 * and per-action registry bits (bit action-1). Unknown names return false.
 * The two edit-* actions are the fixed-owner Notes notebook handoff; older
 * Notes packages that do not declare them are routed to UNAVAILABLE instead
 * of being handed a deferred edit contract they cannot honour. */
const char* mos_intents_action_name(uint32_t action);
bool mos_intents_action_from_name(const char* name, uint32_t* action_out);
uint32_t mos_intents_action_bit(uint32_t action);

/* Validate a caller-supplied payload (header/version/action/fields/UTF-8/
 * dates/paths/phone/source context) without copying or mutating state. */
mos_result_t mos_intents_validate(const mos_intent_t* intent, uint32_t intent_size);

/* Native submit seam (native Reader/shell): same validation and one-in-flight
 * state machine as the app ABI, but no manifest permission gate. `source_id`
 * uses the app-id grammar ("reader" for native mReader). The app-to-app
 * notebook handoff actions (edit-note/edit-daily-note) are rejected here with
 * MOS_ERR_UNSUPPORTED; the new flags are valid only with those actions. */
mos_result_t mos_intents_submit_native(const char* source_id,
                                       const mos_intent_t* intent,
                                       uint32_t intent_size,
                                       uint32_t* request_id_out);

/* App ABI backing calls (bound id + manifest permissions supplied by mos_abi.c
 * while the app is running). */
mos_result_t mos_intents_submit_app(const char* app_id, uint32_t permissions,
                                    const mos_intent_t* intent, uint32_t intent_size,
                                    uint32_t* request_id_out);
mos_result_t mos_intents_status_app(const char* app_id, mos_intent_result_t* out,
                                    uint32_t out_size);
mos_result_t mos_intents_take_app(const char* app_id, uint32_t permissions,
                                  uint32_t request_id, mos_intent_t* out,
                                  uint32_t out_size);
mos_result_t mos_intents_finish_app(const char* app_id, uint32_t permissions,
                                    uint32_t request_id, uint32_t outcome);

/* UI-pump routing descriptor copied for the shell. request_id==0 means no
 * queued request. When dispatch is false and request_id is nonzero the queued
 * request already reached a terminal outcome (outcome set; e.g. BUSY,
 * UNAVAILABLE, DENIED, UNSUPPORTED) and no navigation should happen. The
 * intent copy is owned by the runtime slot and valid for this call. */
typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t request_id;
    uint32_t action;
    uint32_t outcome;      /* terminal outcome when dispatch == false */
    bool dispatch;         /* true: shell must launch/route target */
    bool native_target;    /* true: built-in native target ("reader") */
    char source_id[MOS_INTENT_APP_ID_MAX + 1];
    char target_id[MOS_INTENT_APP_ID_MAX + 1];
    mos_intent_t intent;
} mos_intent_dispatch_t;

/* Call on the shell UI pump after callbacks return. ui_busy (call overlay or
 * other modal capture) fails the queued request with MOS_INTENT_OUTCOME_BUSY
 * instead of navigating. A request transitions QUEUED -> ROUTING only once. */
mos_result_t mos_intents_dispatch(mos_intent_dispatch_t* out, uint32_t out_size,
                                  bool ui_busy);
/* Shell navigation ack for a dispatched request: turns ROUTING into HANDLER
 * (launched) or terminal CANCELLED? launched==false finishes FAILED and clears
 * the active request. Stale request ids are ignored. */
void mos_intents_route_ack(uint32_t request_id, bool launched);
/* Native target completion / shell cancellation of a matching request id.
 * Only phases ROUTING/HANDLER are valid; stale ids return MOS_ERR_INVALID. */
mos_result_t mos_intents_finish_native(uint32_t request_id, uint32_t outcome);
uint32_t mos_intents_active_request_id(void);
/* Runtime lifecycle hook: clear orphaned pending state when an app releases.
 * QUEUED source release cancels; ROUTING shell navigation survives; HANDLER
 * target release without finish cancels. Never reenters callbacks. */
void mos_intents_on_app_released(const char* app_id);

bool mos_intents_source_permitted(uint32_t action, uint32_t permissions);
bool mos_intents_handler_permitted(uint32_t action, uint32_t permissions);
/* Fixed first-party ownership for an action plus subset of actions that are
 * built into native firmware. */
bool mos_intents_fixed_owner(uint32_t action, const char** owner_id, bool* native);
/* Deterministic fallback text for toasts/results (fixed static string). */
const char* mos_intents_fallback_text(uint32_t action, uint32_t outcome);
bool mos_intents_outcome_terminal(uint32_t outcome);

/* Resolve a validated public "user/..." path via the runtime scoping helper
 * (mos_path_user_resolve; no sd/private escape). */
bool mos_intents_resolve_user_path(const char* public_path, char* absolute_out,
                                   size_t cap);

#ifdef __cplusplus
}
#endif
