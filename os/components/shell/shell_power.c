/* Auto-sleep, auto power-off and the power-key hold. UI task only.
 *
 * Screen sleep alone keeps the processor, Wi-Fi and audio chip running and
 * empties the battery in days, so an unused device must end up powered off:
 *   awake, unused for AUTO_SLEEP_MS          -> screen sleep
 *   asleep on battery for AUTO_OFF_*_MS      -> close the app, power off
 *   lower side key held for HOLD_OFF_MS      -> the same, at once (a press: the light)
 * Calls, installs, updates, disk mode and an app's keep_awake() (a running
 * timer) postpone both automatic steps. Playback, recording, network transfers
 * and USB power postpone only the power-off. Without such work Wi-Fi goes off
 * RADIO_OFF_MS into sleep, and then the whole chip stops (light sleep) except
 * for a short battery check every SLICE_MS.
 *
 * On battery an empty cell always ends in a shutdown, whatever is running: at
 * 0 % once installs and calls are done, at BATTERY_CUTOFF_MV regardless (only a
 * firmware write may finish). The HAL has a last cutoff below that.
 */
#include "esp_log.h"

#include "mos_audio.h"
#include "mos_audio_microphone.h"
#include "mos_fileshare.h"
#include "mos_firmware.h"
#include "mos_hal.h"
#include "mos_net.h"
#include "mos_runtime.h"
#include "mos_shell.h"
#include "mos_usbdisk.h"
#include "shell_internal.h"

static const char* TAG = "mos.power";

#ifdef MOS_POWER_FAST_TEST
#define AUTO_SLEEP_MS 15000u
#define AUTO_OFF_AWAKE_MS 20000u
#define AUTO_OFF_LIGHT_MS 60000u
#define RADIO_OFF_MS 5000u
#define SLICE_MS 5000u
#else
#define AUTO_SLEEP_MS (5u * 60u * 1000u)
#define AUTO_OFF_AWAKE_MS (10u * 60u * 1000u) /* light sleep did not work */
#define AUTO_OFF_LIGHT_MS (30u * 60u * 1000u) /* the vendor's default */
#define RADIO_OFF_MS 60000u
#define SLICE_MS 60000u
#endif
#define HOLD_OFF_MS 3000u
#define CHECK_MS 1000u
#define KEY_AWAKE_MS 2000u /* after a key wake: time to read the press or a hold */
#define BATTERY_CHECK_MS 10000u
#define BATTERY_RECHECK_MS 2000u  /* once low: confirm it is not a load dip */
#define BATTERY_CONFIRM 3
#define BATTERY_EMPTY_MV 3300     /* shown as 0 % */
#define BATTERY_CUTOFF_MV 3100    /* the vendor's limit */
#define DRAW_TIMEOUT_MS 10000u  /* a panel fault must not keep the device on */
#define DRAIN_TIMEOUT_MS 5000u  /* app workers finishing their last write */

static uint32_t s_idle_since;
static uint32_t s_checked;
static uint32_t s_share_requests;
static bool s_started;
static bool s_was_asleep;
static bool s_hold_used;
static bool s_off;
static uint32_t s_off_since;
static bool s_off_drawn;
static bool s_off_empty;
static bool s_radio_paused;
static bool s_light;          /* light sleep worked during this sleep */
static uint32_t s_key_wake;   /* tick of the last key wake, 0 = none */
static uint32_t s_battery_checked;
static int s_battery_low;
static int s_battery_warned = 100;

/* Cutting power now could damage an install, an update or the card. */
static const char* unsafe_reason(void) {
    if (mos_firmware_busy()) return "Wait for the firmware operation to finish.";
    mos_app_install_status_t install;
    mos_app_install_status(&install);
    if (install.busy) return "Wait for the app to finish installing.";
    mos_update_status_t update;
    mos_update_status(&update);
    if (update.busy) return "Wait for the update check to finish.";
    const mos_usbdisk_state_t disk = mos_usbdisk_state();
    if (disk != MOS_USBDISK_STATE_IDLE && disk != MOS_USBDISK_STATE_UNSUPPORTED &&
        disk != MOS_USBDISK_STATE_ERROR) return "Stop USB disk mode first.";
    if (mos_shell_overlay_captures_input()) return "End the call first.";
    return NULL;
}

/* Work that continues behind the sleep page but would stop without power. */
static bool background_work(void) {
    mos_audio_status_t audio;
    if (mos_audio_status(&audio) == MOS_AUDIO_OK && audio.playing && !audio.paused) return true;
    mos_microphone_info_t mic = {.struct_size = sizeof(mic), .version = MOS_MICROPHONE_INFO_VERSION};
    if (mos_audio_capture_info(&mic, sizeof(mic)) == MOS_OK && mic.state == MOS_MICROPHONE_RECORDING) return true;
    /* Only real traffic counts: Transfer left on must not drain the battery. */
    const uint32_t requests = mos_fileshare_running() ? mos_fileshare_requests() : 0;
    const bool traffic = requests != s_share_requests;
    s_share_requests = requests;
    return traffic;
}

static void power_off_begin(const char* why) {
    ESP_LOGI(TAG, "power off: %s", why);
    mos_hal_light_sleep_report();
    s_off = true;
    s_off_since = lv_tick_get();
    s_off_drawn = false;
    (void)mos_audio_capture_stop();
    (void)mos_audio_stop();
    mos_shell_home(); /* closes the app or book, which saves its state */
    mos_screen_show_off(s_off_empty);
}

static void power_off_step(void) {
    const uint32_t now = lv_tick_get();
    if (!s_off_drawn) {
        if (!mos_display_sleep_drawn() && now - s_off_since < DRAW_TIMEOUT_MS) return;
        s_off_drawn = true;
        s_off_since = now;
    }
    if (!mos_runtime_prepare_shutdown() && now - s_off_since < DRAIN_TIMEOUT_MS) return;
    (void)mos_fileshare_stop();
    if (s_off_empty) mos_hal_battery_cutoff();
    else mos_hal_poweroff();
}

static void radio_pause(bool on) {
    if (s_radio_paused == on) return;
    s_radio_paused = on;
    (void)mos_net_wifi_pause(on);
}

static void battery_poll(uint32_t now) {
    if (now - s_battery_checked < (s_battery_low ? BATTERY_RECHECK_MS : BATTERY_CHECK_MS)) return;
    s_battery_checked = now;
    const int mv = mos_hal_battery_mv();
    if (mv <= 0) return; /* unknown is not empty */
    if (mos_hal_external_power()) {
        s_battery_low = 0;
        s_battery_warned = 100;
        return;
    }
    if (mv <= BATTERY_EMPTY_MV) {
        if (s_battery_low < BATTERY_CONFIRM) ++s_battery_low;
        if (s_battery_low < BATTERY_CONFIRM) return;
        if (mv <= BATTERY_CUTOFF_MV ? mos_firmware_busy() : unsafe_reason() != NULL) return;
        s_off_empty = true;
        power_off_begin("battery empty");
        return;
    }
    s_battery_low = 0;
    const int percent = mos_hal_battery_percent();
    const int level = percent <= 5 ? 5 : percent <= 10 ? 10 : 100;
    if (percent >= 0 && level < s_battery_warned && !mos_screen_asleep()) {
        s_battery_warned = level;
        mos_ui_toast(level == 5 ? "Battery almost empty. Charge it now." : "Battery low. Charge it soon.");
    }
}

/* Returns after a timer or key wake, or at once if something is still busy. */
static void light_sleep(uint32_t left_ms) {
    if (!s_radio_paused || !mos_net_wifi_radio_off() || !mos_display_sleep_drawn() || s_battery_low ||
        mos_hal_power_key_held_ms() != 0) return;
    if (s_key_wake && lv_tick_get() - s_key_wake < KEY_AWAKE_MS) return;
    s_key_wake = 0;
    const mos_hal_wake_t wake = mos_hal_light_sleep(left_ms < SLICE_MS ? left_ms : SLICE_MS);
    if (wake != MOS_HAL_WAKE_REFUSED) s_light = true;
    if (wake == MOS_HAL_WAKE_KEY) {
        s_key_wake = lv_tick_get();
        if (!s_key_wake) s_key_wake = 1;
    }
}

bool mos_shell_powering_off(void) { return s_off; }

void mos_shell_power_input(void) {
    /* Touches in a bag must not postpone the power-off of a sleeping device. */
    if (!mos_screen_asleep()) s_idle_since = lv_tick_get();
}

void mos_shell_power_poll(void) {
    if (s_off) {
        power_off_step();
        return;
    }
    const uint32_t held = mos_hal_power_key_held_ms();
    if (held == 0) s_hold_used = false;
    if (held >= HOLD_OFF_MS && !s_hold_used) {
        s_hold_used = true;
        const char* wait = unsafe_reason();
        if (!wait) {
            power_off_begin("key held");
            return;
        }
        if (!mos_screen_asleep()) mos_ui_toast(wait);
    }

    const uint32_t now = lv_tick_get();
    if (now - s_checked < CHECK_MS) return;
    s_checked = now;
    battery_poll(now);
    if (s_off) return;
    const bool asleep = mos_screen_asleep();
    if (!s_started || asleep != s_was_asleep) {
        s_started = true;
        s_was_asleep = asleep;
        s_idle_since = now;
        s_light = false;
        if (!asleep) mos_hal_light_sleep_report();
    }
    if (unsafe_reason() || mos_hal_awake_requested() ||
        (asleep && (background_work() || mos_hal_external_power() || mos_shell_cable_connected()))) {
        s_idle_since = now;
        radio_pause(false);
        return;
    }
    const uint32_t idle = now - s_idle_since;
    /* Transfer waits for a computer, so it keeps Wi-Fi until the power-off. */
    radio_pause(asleep && idle >= RADIO_OFF_MS && !mos_fileshare_running());
    if (!asleep && idle >= AUTO_SLEEP_MS) {
        ESP_LOGI(TAG, "auto sleep");
        mos_screen_sleep();
    } else if (asleep) {
        const uint32_t off = s_light ? AUTO_OFF_LIGHT_MS : AUTO_OFF_AWAKE_MS;
        if (idle >= off) power_off_begin("unused");
        else light_sleep(off - idle);
    }
}
