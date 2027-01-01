#pragma once
/* Core services contract: settings, time, notifications, keyboard. */
#include <stdbool.h>
#include <stdint.h>
#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Settings: string key/value in the "mos" namespace, persisted to NVS. */
bool mos_svc_settings_get(const char* key, char* out, uint32_t max_bytes);
bool mos_svc_settings_set(const char* key, const char* value);
int32_t mos_svc_settings_get_int(const char* key, int32_t fallback);
bool mos_svc_settings_set_int(const char* key, int32_t value);

/* UTC epoch seconds; 0 when the clock is not set. */
int64_t mos_svc_time(void);
const char* mos_svc_language(void);

/* Appended in W28: locale.language drives the string above; the clock offset
 * is locale.tz_offset_min (minutes east of UTC, default 0, clamped to
 * -840..840). Both are ordinary persisted settings. */
int64_t mos_svc_local_time(void);

/* Formats a UTC epoch as local wall-clock time: "HH:MM" (clock24) or "h:MM".
 * epoch_utc <= 0 writes "--:--" and returns false. out holds 6 bytes. */
bool mos_svc_format_clock(int64_t epoch_utc, int32_t tz_offset_min, bool clock24, char* out,
                          uint32_t max_bytes);

/* System UI. Must be called on the UI thread. */
void mos_svc_toast(const char* text);
void mos_svc_keep_awake(bool on);

/* Physical keyboard (BLE HID host). Polled by the UI input loop; returns one event. */
bool mos_svc_keyboard_poll(mos_key_event_t* out);

/* Idempotent one-time bring-up (NVS, locale cache, RTC probe). Optional:
 * every entry point initializes lazily, so existing callers need no change;
 * app_main can call it once after mos_hal_init() for a deterministic log. */
void mos_svc_init(void);

#ifdef __cplusplus
}
#endif
