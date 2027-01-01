/*
 * Stub HAL/services/runtime/shell for the host preview. Strong definitions
 * here stand in for the components that are not compiled into the preview;
 * the weak hooks in shell_overlay.c / shell_shade.c bind to them exactly as
 * they would bind to the real services on the device.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <lvgl.h>

#include "mos_audio.h"
#include "mos_audio_microphone.h"
#include "mos_audio_session.h"
#include "mos_cellular.h"
#include "mos_fileshare.h"
#include "mos_firmware.h"
#include "mos_hal.h"
#include "mos_net.h"
#include "mos_runtime.h"
#include "mos_services.h"
#include "mos_shell.h"
#include "mos_usbdisk.h"
#include "shell_internal.h"
#include "mos_intents.h"
#include "mos_time_snapshot.h"
#include "host_stubs.h"

/* ------------------------------------------------------------- preview -- */

static int s_apps = 12;
static bool s_reader = true;
extern int host_firmware_roles;
mos_firmware_status_t host_firmware;
int host_firmware_requests;
bool host_firmware_refuse_start;
mos_firmware_action_t host_firmware_action;
char host_firmware_source[96];
void mos_firmware_init(void) {}
void mos_firmware_boot_ready(void) {}
void mos_firmware_confirm_boot(void) {}
bool host_rollback_notice;
bool mos_firmware_take_rollback_notice(void) {
    bool was = host_rollback_notice;
    host_rollback_notice = false;
    return was;
}
bool mos_firmware_busy(void) { return host_firmware.busy; }
void mos_firmware_status(mos_firmware_status_t* st) { *st = host_firmware; }
/* Role API (fwroles stage). Role 0 is host_firmware, so the legacy single-role
 * tests are unchanged; role 1 is host_firmware_writer, which shares the worker
 * state (busy, stage, progress, message) with the reader like the real service. */
int host_firmware_roles = 1;
mos_firmware_status_t host_firmware_writer;
mos_firmware_role_t host_firmware_last_role;
int host_firmware_role_requests[2];
int mos_firmware_roles(void) { return host_firmware_roles; }
void mos_firmware_role_status(mos_firmware_role_t role, mos_firmware_status_t* st) {
    if (role == MOS_FIRMWARE_ROLE_WRITER && host_firmware_roles >= 2) {
        *st = host_firmware_writer;
        st->enabled = host_firmware.enabled;
        st->busy = host_firmware.busy;
        memcpy(st->stage, host_firmware.stage, sizeof(st->stage));
        memcpy(st->message, host_firmware.message, sizeof(st->message));
        st->completed = host_firmware.completed;
        st->total = host_firmware.total;
        st->percent = host_firmware.percent;
    } else {
        *st = host_firmware;
    }
}
bool mos_firmware_start(mos_firmware_action_t action, const char* name);
bool mos_firmware_role_start(mos_firmware_role_t role, mos_firmware_action_t action, const char* name) {
    if ((int)role >= (host_firmware_roles >= 2 ? 2 : 1)) return false;
    host_firmware_last_role = role;
    ++host_firmware_role_requests[role];
    /* Same refusal text and no-erase behaviour as the real role allow-list. */
    if (host_firmware_roles >= 2 && action == MOS_FIRMWARE_INSTALL && name && !host_firmware.busy) {
        const bool reader_image = !strcmp(name, "reader.bin");
        const bool writer_image = !strcmp(name, "writer.bin");
        if (role == MOS_FIRMWARE_ROLE_WRITER && reader_image) {
            snprintf(host_firmware.message, sizeof(host_firmware.message),
                     "Not a writer firmware. Choose a writer image. Slot unchanged.");
            return true;
        }
        if (role == MOS_FIRMWARE_ROLE_READER && writer_image) {
            snprintf(host_firmware.message, sizeof(host_firmware.message),
                     "Not a reader firmware. Choose a reader image. Slot unchanged.");
            return true;
        }
    }
    return mos_firmware_start(action, name);
}
bool mos_firmware_start(mos_firmware_action_t action, const char* name) {
    if (!host_firmware.enabled || host_firmware.busy) return false;
    if (host_firmware_refuse_start) {
        snprintf(host_firmware.message, sizeof(host_firmware.message), "Wait for the previous app to finish closing, then retry.");
        return false;
    }
    ++host_firmware_requests;
    host_firmware_action = action;
    snprintf(host_firmware_source, sizeof(host_firmware_source), "%s", name ? name : "");
    host_firmware.busy = true;
    snprintf(host_firmware.message, sizeof(host_firmware.message), "Keep power connected and leave the SD card inserted until finished.");
    return true;
}
int mos_firmware_sources(char names[][96], int cap) {
    if (cap < 2 || host_firmware.busy) return 0;
    snprintf(names[0], 96, "reader.bin");
    snprintf(names[1], 96, "mos.bin");
    if (host_firmware_roles >= 2 && cap > 2) {
        snprintf(names[2], 96, "writer.bin");
        return 3;
    }
    return 2;
}

void host_preview_set_apps(int count) { s_apps = count < 0 ? 0 : count; }
void host_preview_set_reader(bool on) { s_reader = on; }

/* ------------------------------------------------------------------ hal -- */

int mos_hal_display_size(int32_t* w, int32_t* h) { *w = 684; *h = 1216; return 0; }
mos_hal_fb_t* mos_hal_framebuffer(void) { return NULL; }
int mos_hal_flush(mos_hal_refresh_t mode) { (void)mode; return 0; }
void mos_hal_fb_dirty_rows(int32_t y0, int32_t y1) { (void)y0; (void)y1; }
bool mos_hal_panel_busy(void) { return false; }
bool mos_hal_panel_io_lock(uint32_t timeout_ms) { (void)timeout_ms; return true; }
void mos_hal_panel_io_unlock(void) {}
bool mos_hal_touch_poll(mos_hal_touch_t* out) { (void)out; return false; }
bool mos_hal_key_poll(mos_hal_key_t* out) { (void)out; return false; }
int host_battery_percent = 87, host_battery_mv = 3900, host_cutoffs;
int mos_hal_battery_percent(void) { return host_battery_percent; }
int mos_hal_battery_mv(void) { return host_battery_mv; }
void mos_hal_battery_cutoff(void) { ++host_cutoffs; }
bool mos_hal_charging(void) { return false; }
bool host_awake_requested, host_external_power, host_sleep_drawn = true, host_drained = true;
uint32_t host_power_held_ms;
int host_poweroffs, host_home_calls;
void mos_hal_keep_awake(bool on) { host_awake_requested = on; }
bool mos_hal_awake_requested(void) { return host_awake_requested; }
bool mos_hal_external_power(void) { return host_external_power; }
bool host_cable;
bool mos_shell_cable_connected(void) { return host_cable; }
uint32_t mos_hal_power_key_held_ms(void) { return host_power_held_ms; }
void mos_hal_poweroff(void) { ++host_poweroffs; }
/* 0 = refused (the default), else the wake the next light sleep reports. */
int host_light_wake, host_light_sleeps, host_light_reports;
uint32_t host_light_ms;
mos_hal_wake_t mos_hal_light_sleep(uint32_t max_ms) {
    if (!host_light_wake) return MOS_HAL_WAKE_REFUSED;
    ++host_light_sleeps;
    host_light_ms = max_ms;
    return (mos_hal_wake_t)host_light_wake;
}
void mos_hal_light_sleep_report(void) { ++host_light_reports; }
void mos_display_sleep_redraw(void) {}
bool mos_display_sleep_drawn(void) { return host_sleep_drawn; }
bool mos_runtime_prepare_shutdown(void) { return host_drained; }
int mos_audio_stop(void) { return MOS_AUDIO_OK; }
int mos_audio_capture_stop(void) { return MOS_AUDIO_OK; }
mos_result_t mos_audio_capture_info(mos_microphone_info_t* out, uint32_t out_size) {
    (void)out;
    (void)out_size;
    return MOS_ERR_UNSUPPORTED;
}
int mos_hal_sd_mount(void) { return 0; }
bool mos_hal_sd_ready(void) { return true; }
const char* mos_hal_sd_root(void) { return "/sd"; }
static int saved_light = 60, saved_warmth = 30, saved_last = 50;
static int applied_light, applied_warmth;
static bool fail_light_once;
void host_fail_next_light_write(void) { fail_light_once = true; }
int host_brightness(void) { return applied_light; }
bool host_light_matches(int light, int warmth) {
    return applied_light == light && applied_warmth == warmth && saved_light == light && saved_warmth == warmth;
}
int mos_hal_frontlight(int percent, int warmth) {
    if (fail_light_once) {
        fail_light_once = false;
        return -1;
    }
    applied_light = percent;
    applied_warmth = warmth;
    return 0;
}

/* ------------------------------------------------------------- services -- */

static int32_t s_clock24 = 1;
static int32_t s_home_variant = 0; /* W34 device default */
static int32_t s_migrated = 1;

/* Preview-only: pick the home layout before mos_home_build() reads it. */
void host_preview_set_home_variant(int variant) { s_home_variant = variant; }

char host_pinned[160];
static char s_fw_target[64], s_fw_running[64], s_fw_previous[64];
static const char* setting_value(const char* key) {
    if (strcmp(key, "home.pinned") == 0) return host_pinned[0] ? host_pinned : NULL;
    if (strcmp(key, "update.fw_target") == 0) return s_fw_target[0] ? s_fw_target : NULL;
    if (strcmp(key, "update.fw_running") == 0) return s_fw_running[0] ? s_fw_running : NULL;
    if (strcmp(key, "update.fw_previous") == 0) return s_fw_previous[0] ? s_fw_previous : NULL;
    if (strcmp(key, "ui.clock24") == 0) return s_clock24 ? "1" : "0";
    if (s_reader && strcmp(key, "reader.title") == 0) return "The Left Hand of Darkness";
    if (s_reader && strcmp(key, "reader.chapter") == 0) return "Chapter 7";
    return NULL;
}

bool mos_svc_settings_get(const char* key, char* out, uint32_t max_bytes) {
    const char* v = setting_value(key);
    if (!v) return false;
    snprintf(out, max_bytes, "%s", v);
    return true;
}
bool mos_svc_settings_set(const char* key, const char* value) {
    if (strcmp(key, "home.pinned") == 0) snprintf(host_pinned, sizeof(host_pinned), "%s", value);
    if (strcmp(key, "update.fw_target") == 0) snprintf(s_fw_target, sizeof(s_fw_target), "%s", value);
    if (strcmp(key, "update.fw_running") == 0) snprintf(s_fw_running, sizeof(s_fw_running), "%s", value);
    if (strcmp(key, "update.fw_previous") == 0) snprintf(s_fw_previous, sizeof(s_fw_previous), "%s", value);
    return true;
}
int32_t mos_svc_settings_get_int(const char* key, int32_t fallback) {
    if (strcmp(key, "ui.clock24") == 0) return s_clock24;
    if (strcmp(key, "reader.percent") == 0) return s_reader ? 64 : 0;
    if (strcmp(key, "display.home_variant") == 0) return s_home_variant;
    if (strcmp(key, "display.home_variant.default_v2") == 0) return s_migrated;
    if (strcmp(key, "display.frontlight") == 0) return saved_light;
    if (strcmp(key, "display.light_last") == 0) return saved_last;
    if (strcmp(key, "display.frontlight_warmth") == 0) return saved_warmth;
    return fallback;
}
bool mos_svc_settings_set_int(const char* key, int32_t value) {
    if (strcmp(key, "display.frontlight") == 0) saved_light = value;
    if (strcmp(key, "display.light_last") == 0) saved_last = value;
    if (strcmp(key, "display.frontlight_warmth") == 0) saved_warmth = value;
    if (strcmp(key, "ui.clock24") == 0) s_clock24 = value;
    if (strcmp(key, "display.home_variant") == 0) s_home_variant = value;
    if (strcmp(key, "display.home_variant.default_v2") == 0) s_migrated = value;
    return true;
}
int64_t mos_svc_time(void) {
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = 2026 - 1900;
    t.tm_mon = 11;
    t.tm_mday = 14;
    t.tm_hour = 9;
    t.tm_min = 41;
    t.tm_isdst = 0;
    return (int64_t)mktime(&t);
}
const char* mos_svc_language(void) { return "en-US"; }
void mos_svc_toast(const char* text) { (void)text; }
void mos_svc_keep_awake(bool on) { (void)on; }
bool mos_svc_keyboard_poll(mos_key_event_t* out) { (void)out; return false; }

/* -------------------------------------------------------------- runtime -- */

typedef struct {
    const char* id;
    const char* name;
    const char* version;
} sample_app_t;

static const sample_app_t k_apps[] = {
    {"calculator", "Calculator", "1.0"},  {"converter", "Converter", "1.0"},
    {"dictionary", "Dictionary", "1.1"},  {"files", "Files", "1.1"},
    {"flashcards", "Flashcards", "1.0"},  {"games", "Games", "1.0"},
    {"microslate", "MicroSlate Writer", "1.0"}, {"mp3player", "Music", "0.5"},
    {"opencode", "OpenCode", "1.0"},      {"readlater", "Read later", "1.0"},
    {"rss", "RSS Digest", "0.7"},         {"timer", "Timer", "1.0"},
    {"vault", "Vault", "1.0"},            {"wikipedia", "Wikipedia", "1.0"},
    {"crossink", "CrossInk", "1.0"},      {"crosspoint", "CrossPoint", "1.0"},
    {"reddit", "Reddit", "1.0"},
};

#define HOST_APP_MAX ((int)(sizeof(k_apps) / sizeof(k_apps[0])))
static bool s_app_removed[HOST_APP_MAX];
static int s_open_calls;
static bool s_remove_fail;
static int s_remove_calls;
static char s_remove_id[48];
static bool s_remove_keep_data;

void host_preview_reset_apps_state(void) {
    memset(s_app_removed, 0, sizeof(s_app_removed));
    s_open_calls = 0;
    s_remove_fail = false;
    s_remove_calls = 0;
    s_remove_id[0] = '\0';
    s_remove_keep_data = false;
}
void host_fail_next_remove(void) { s_remove_fail = true; }
int host_remove_calls(void) { return s_remove_calls; }
const char* host_removed_id(void) { return s_remove_id; }
bool host_removed_keep_data(void) { return s_remove_keep_data; }
int host_open_calls(void) { return s_open_calls; }

static int host_app_limit(void) {
    const int n = (int)(sizeof(k_apps) / sizeof(k_apps[0]));
    return s_apps < n ? s_apps : n;
}

int mos_app_count(void) {
    int count = 0;
    for (int i = 0; i < host_app_limit(); ++i) {
        if (!s_app_removed[i]) ++count;
    }
    return count;
}
bool mos_app_info(int32_t index, mos_app_info_t* out) {
    if (index < 0) return false;
    int seen = 0;
    for (int i = 0; i < host_app_limit(); ++i) {
        if (s_app_removed[i]) continue;
        if (seen++ != index) continue;
        memset(out, 0, sizeof(*out));
        snprintf(out->id, sizeof(out->id), "%s", k_apps[i].id);
        snprintf(out->name, sizeof(out->name), "%s", k_apps[i].name);
        snprintf(out->version, sizeof(out->version), "%s", k_apps[i].version);
        out->size = 48000;
        return true;
    }
    return false;
}
const char* mos_app_running_id(void) { return NULL; }
int mos_app_install(const char* mospkg_path) { (void)mospkg_path; return 0; }

/* Local catalog + async install stubs for the Add app picker. */
typedef struct {
    const char* id;
    const char* name;
    const char* description;
    const char* version;
    const char* path;
} host_catalog_t;

static const host_catalog_t k_catalog[] = {
    {"calendar", "Calendar", "Offline Gregorian month calendar", "0.1.0",
     "metalio/e-ink/catalog/calendar.mospkg"},
    {"calculator", "Calculator", "Four-function calculator with history", "0.2.0",
     "metalio/e-ink/catalog/calculator.mospkg"},
    {"timer", "Timer", "Stopwatch, countdown presets and custom countdown", "0.2.0",
     "metalio/e-ink/catalog/timer.mospkg"},
};
#define HOST_CATALOG_MAX ((int)(sizeof(k_catalog) / sizeof(k_catalog[0])))
static bool s_catalog_installed[HOST_CATALOG_MAX];
static bool s_install_busy;
static int s_install_result;
static char s_install_message[96];
static int s_install_calls;
static char s_install_path[192];
static int s_install_index = -1;
static int s_catalog_last_count;

void host_addapp_reset(void) {
    memset(s_catalog_installed, 0, sizeof(s_catalog_installed));
    s_install_busy = false;
    s_install_result = 0;
    s_install_message[0] = '\0';
    s_install_calls = 0;
    s_install_path[0] = '\0';
    s_install_index = -1;
    s_catalog_last_count = 0;
}
int host_addapp_calls(void) { return s_install_calls; }
bool host_addapp_busy(void) { return s_install_busy; }
const char* host_addapp_last_path(void) { return s_install_path; }
void host_addapp_finish(bool ok, const char* message) {
    s_install_busy = false;
    s_install_result = ok ? MOS_OK : MOS_ERR_IO;
    snprintf(s_install_message, sizeof(s_install_message), "%s",
             message ? message : "");
    if (ok && s_install_index >= 0 && s_install_index < HOST_CATALOG_MAX) {
        s_catalog_installed[s_install_index] = true;
    }
}
void host_addapp_refuse_start(void) { s_install_busy = true; }

int mos_catalog_scan(mos_catalog_item_t* out, int cap) {
    if (!out || cap <= 0) return 0;
    int count = 0;
    for (int i = 0; i < HOST_CATALOG_MAX && count < cap; ++i) {
        mos_catalog_item_t* item = &out[count++];
        memset(item, 0, sizeof(*item));
        snprintf(item->id, sizeof(item->id), "%s", k_catalog[i].id);
        snprintf(item->name, sizeof(item->name), "%s", k_catalog[i].name);
        snprintf(item->description, sizeof(item->description), "%s",
                 k_catalog[i].description);
        snprintf(item->version, sizeof(item->version), "%s", k_catalog[i].version);
        snprintf(item->path, sizeof(item->path), "%s", k_catalog[i].path);
        for (int j = 0; j < host_app_limit(); ++j) {
            if (!s_app_removed[j] && strcmp(k_apps[j].id, k_catalog[i].id) == 0) {
                item->installed = true;
                snprintf(item->installed_version, sizeof(item->installed_version),
                         "%s", k_apps[j].version);
                break;
            }
        }
        if (s_catalog_installed[i]) {
            item->installed = true;
            snprintf(item->installed_version, sizeof(item->installed_version), "%s",
                     k_catalog[i].version);
        }
    }
    return count;
}

bool mos_catalog_scan_start(mos_catalog_item_t* out, int cap) {
    if (!out || cap <= 0) return false;
    s_catalog_last_count = mos_catalog_scan(out, cap);
    return true;
}

void mos_catalog_scan_status(mos_catalog_status_t* out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->busy = false;
    out->count = s_catalog_last_count;
}

bool mos_app_install_start(const char* mospkg_path) {
    if (s_install_busy || !mospkg_path) return false;
    ++s_install_calls;
    snprintf(s_install_path, sizeof(s_install_path), "%s", mospkg_path);
    s_install_busy = true;
    s_install_result = MOS_OK;
    s_install_message[0] = '\0';
    s_install_index = -1;
    for (int i = 0; i < HOST_CATALOG_MAX; ++i) {
        if (strcmp(k_catalog[i].path, mospkg_path) == 0) {
            s_install_index = i;
            break;
        }
    }
    return true;
}

void mos_app_install_status(mos_app_install_status_t* out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->busy = s_install_busy;
    out->result = s_install_result;
    snprintf(out->message, sizeof(out->message), "%s", s_install_message);
}
/* Wi-Fi updater: the host has no update server; a check finishes at once.
 * host_update_fw_ready pretends a newer mOS is waiting on the card. */
bool host_update_fw_ready;
static bool s_update_checked;
bool mos_update_font_start(const char* filename) { (void)filename; return false; }
bool mos_update_check_start(void) {
    s_update_checked = true;
    return true;
}
void mos_update_status(mos_update_status_t* out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (host_update_fw_ready) {
        out->finished = true;
        out->firmware_ready = true;
        snprintf(out->firmware_tag, sizeof(out->firmware_tag), "mOS-20261221-0900+hl-20261221");
        snprintf(out->firmware_file, sizeof(out->firmware_file), "mos-wifi-aaaabbbbcccc.bin");
        snprintf(out->message, sizeof(out->message), "Apps are up to date. An mOS update is ready.");
        return;
    }
    out->finished = s_update_checked;
    out->failed = s_update_checked;
    snprintf(out->message, sizeof(out->message), "%s",
             s_update_checked ? "No update server found. Start tools/update-server.py on the PC."
                              : "");
}
bool mos_update_running_build(char tag[33], char elf12[13]) {
    snprintf(tag, 33, "mOS-20261220-1154");
    snprintf(elf12, 13, "5b40da71d481");
    return true;
}
int mos_app_remove(const char* id, bool keep_data) {
    ++s_remove_calls;
    snprintf(s_remove_id, sizeof(s_remove_id), "%s", id ? id : "");
    s_remove_keep_data = keep_data;
    if (s_remove_fail) {
        s_remove_fail = false;
        return MOS_ERR_IO;
    }
    for (int i = 0; i < host_app_limit(); ++i) {
        if (!s_app_removed[i] && strcmp(k_apps[i].id, id) == 0) {
            s_app_removed[i] = true;
            return MOS_OK;
        }
    }
    return MOS_ERR_INVALID;
}
int mos_app_launch(const char* id) { (void)id; return 0; }
void mos_app_close(void) {}
const struct mos_api* mos_runtime_api(void) { return NULL; }
const char* mos_runtime_last_crash(void) { return NULL; }
int mos_runtime_init(void) { return 0; }
void mos_runtime_suspend(void) {}
void mos_runtime_resume(void) {}

/* Installed app directories for shell_icons.c. test_icons.py --stage fills the
 * tree and build.sh points MOS_PREVIEW_APPS_ROOT at it; unset means "no
 * artwork", so the tiles fall back to the glyph font. */
void mos_apps_root_path(char* out, size_t cap) {
    const char* root = getenv("MOS_PREVIEW_APPS_ROOT");
    snprintf(out, cap, "%s", root ? root : "");
}

void mos_app_root_path(char* out, size_t cap, const char* id) {
    const char* root = getenv("MOS_PREVIEW_APPS_ROOT");
    if (!root || !root[0] || !id) {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap, "%s/%s", root, id);
}

/* ------------------------------------------------------------------ net -- */

static bool wifi_saved = true;
static bool wifi_disconnected;
bool host_wifi_save_failed;
static int wifi_joins;
static int wifi_scans;
void host_wifi_reset(void) { wifi_saved = false; wifi_joins = 0; wifi_scans = 0; }
int host_wifi_joins(void) { return wifi_joins; }
int host_wifi_scans(void) { return wifi_scans; }
bool host_wifi_paused;
int mos_net_wifi_pause(bool on) { host_wifi_paused = on; return MOS_NET_OK; }
bool host_radio_on;
bool mos_net_wifi_radio_off(void) { return !host_radio_on; }
bool mos_net_wifi_has_credentials(void) { return wifi_saved; }
int mos_net_wifi_connect(const char* name, const char* password) {
    ++wifi_joins;
    if (strcmp(name, "MosHome") || strcmp(password, "test-only")) return MOS_NET_ERR_ARG;
    wifi_saved = true;
    wifi_disconnected = false;
    return MOS_NET_OK;
}
int mos_net_wifi_scan(mos_net_wifi_ap_t* out, size_t max) {
    /* Two of these share an SSID: the page must show one row per network, so
     * the device-side merge is exercised by net/host_test, and this stub only
     * hands the UI a realistic already-merged list. A cafe next door is open
     * and must be refused with a message instead of the password form. */
    static const mos_net_wifi_ap_t ap[] = {
        {"MosHome", -48, 6, MOS_NET_WIFI_AUTH_WPA2},
        {"Cafe Guest", -71, 11, MOS_NET_WIFI_AUTH_OPEN},
        {"Neighbour", -82, 1, MOS_NET_WIFI_AUTH_WPA3},
    };
    ++wifi_scans;
    size_t n = sizeof(ap) / sizeof(ap[0]);
    if (n > max) n = max;
    memcpy(out, ap, sizeof(ap[0]) * n);
    return (int)n;
}
int mos_net_wifi_status(mos_net_wifi_status_t* out) {
    memset(out, 0, sizeof(*out));
    out->save_failed = host_wifi_save_failed;
    if (!wifi_saved || wifi_disconnected) return MOS_NET_OK;
    out->state = MOS_NET_WIFI_CONNECTED;
    snprintf(out->ssid, sizeof(out->ssid), "%s", "MosHome");
    snprintf(out->ip, sizeof(out->ip), "%s", "192.168.1.77");
    out->rssi = -54;
    out->channel = 6;
    return MOS_NET_OK;
}
void mos_net_wifi_saved(mos_net_wifi_saved_t* out) {
    *out = (mos_net_wifi_saved_t){.count = wifi_saved ? 4 : 0,
        .ssid = {"MosHome", "Work", "Office", "Oldest"}};
}
int mos_net_wifi_connect_saved(const char* name) {
    ++wifi_joins;
    if (!wifi_saved || strcmp(name, "MosHome")) return MOS_NET_ERR_STATE;
    wifi_disconnected = false;
    return MOS_NET_OK;
}
int mos_net_wifi_forget_saved(const char* name) {
    if (strcmp(name, "MosHome")) return MOS_NET_ERR_ARG;
    wifi_saved = false;
    return MOS_NET_OK;
}
int mos_net_wifi_connect_stored(void) { return MOS_NET_OK; }
int mos_net_wifi_disconnect(void) { wifi_disconnected = true; return MOS_NET_OK; }
bool mos_net_ready(void) { return true; }
void mos_net_fetch_clear_cookies(void) { }
/* mos_net_fetch_cancel_* provided by mos_net_fetch_core.c */
const char* mos_net_err_str(mos_net_err_t err) { (void)err; return "error"; }
mos_net_err_t mos_net_fetch_get(const char* url, uint32_t timeout_ms,
                                mos_net_fetch_cancel_t* cancel, mos_net_fetch_data_cb_t cb,
                                void* ctx, mos_net_fetch_result_t* out) {
    (void)timeout_ms; (void)cancel;
    if (out) { memset(out, 0, sizeof(*out)); snprintf(out->final_url, sizeof(out->final_url), "%s", url ? url : ""); }
    if (url && strstr(url, "error.example")) {
        if (out) out->error = MOS_NET_ERR_HTTP;
        return MOS_NET_ERR_HTTP;
    }
    const char* html = "<p>Hello <a href=\"/x\">link</a></p>";
    static char article[4096];
    /* Site view fixture: page CSS, a dark header bar, a list, a table and
     * a link that CSS tries to un-underline. */
    if (url && strstr(url, "/site")) {
        html = "<!doctype html><html><head><title>Site &amp; view</title><style>"
               "/* layout */ body{margin:0;font-family:serif}"
               ".bar{background:#222;color:#fff;padding:8px 12px}"
               ".bar a{color:#fff} a{text-decoration:none}"
               "h1{font-size:2em} .muted{font-size:12px} .hide,.ad{display:none !important}"
               "@media (max-width:600px){h1{font-size:10px}}"
               "nav li{display:inline;margin:0 8px}"
               "</style></head><body>"
               "<div class=\"bar\"><b>Example News</b> <a href=\"/home\">Home</a></div>"
               "<nav><ul><li><a href=\"/a\">World</a></li> <li><a href=\"/b\">Tech</a></li>"
               " <li><a href=\"/c\">Sport</a></li></ul></nav>"
               "<h1>Hello &mdash; site view</h1>"
               "<p class=\"muted\">Posted 21 Dec</p>"
               "<p>This paragraph has <b>bold</b>, <i>italic</i> and a "
               "<a href=\"/story\">story</a> that wraps onto the next line of the panel.</p>"
               "<div class=\"ad\">AD TEXT</div><p hidden>HIDDEN TEXT</p>"
               "<ol><li>First</li><li>Second</li></ol>"
               "<table border=\"1\"><tr><th>Name</th><th>Score</th></tr>"
               "<tr><td>Ada</td><td>10</td></tr><tr><td>Linus</td><td>7</td></tr></table>"
               "<hr><p>Search: <input type=\"text\" placeholder=\"Find\"> <button>Go</button></p>"
               "<script>document.write('SCRIPT TEXT')</script>"
               "</body></html>";
    }
    if (url && strstr(url, "/long")) {
        strcpy(article, "<p><a href=\"/x\">");
        for (int i = 0; i < 400; ++i) strcat(article, "abc\xc3\xa9");
        strcat(article, "</a></p>");
        html = article;
    }
    if (cb) cb((const uint8_t*)html, strlen(html), strlen(html), ctx);
    if (out) {
        out->status = 200;
        snprintf(out->content_type, sizeof(out->content_type), "%s", "text/html");
        out->content = MOS_NET_CONTENT_HTML;
        out->rx_bytes = strlen(html);
        out->error = MOS_NET_OK;
    }
    return MOS_NET_OK;
}

/* Workers run inline here: the stubbed scan returns immediately, and the page
 * still consumes the result through its timer, exactly like the device. */
bool host_defer_web;
static mos_shell_worker_fn web_pending;
void host_web_finish(void) {
    mos_shell_worker_fn fn = web_pending;
    web_pending = NULL;
    if (fn) fn(NULL);
}
static mos_shell_worker_fn camera_worker;
static void* camera_worker_arg;
void host_camera_run(void) {
    mos_shell_worker_fn fn=camera_worker;
    camera_worker=NULL;
    if(fn) fn(camera_worker_arg);
}
bool mos_shell_worker_start(mos_shell_worker_fn fn, const char* name, uint32_t stack, void* arg) {
    (void)stack;
    if (!fn) return false;
    if (host_defer_web && name && strcmp(name, "mos_web") == 0) {
        if (web_pending) return false;
        web_pending = fn;
        return true;
    }
    if (name && strcmp(name,"camera")==0) {
        if(camera_worker) return false;
        camera_worker=fn;camera_worker_arg=arg;return true;
    }
    fn(arg);
    return true;
}

/* ------------------------------------------------------------- cellular -- */

bool mos_cellular_available(void) {
    const char* state = getenv("MOS_PREVIEW_CELL_STATE");
    return state == NULL || strcmp(state, "absent") != 0;
}
int mos_cellular_status(mos_cellular_status_t* out) {
    memset(out, 0, sizeof(*out));
    out->presence = MOS_CELL_PRESENCE_PRESENT;
    out->enabled = true;
    out->state = MOS_CELL_STATE_ONLINE;
    out->sim_ready = true;
    out->reg_state = 1;
    snprintf(out->operator_name, sizeof(out->operator_name), "%s", "Vodafone");
    out->csq = 21;
    out->rssi_dbm = -69;
    snprintf(out->ip, sizeof(out->ip), "%s", "10.34.2.19");
    out->data_up = true;
    const char* state = getenv("MOS_PREVIEW_CELL_STATE");
    if (state != NULL) {
        out->data_up = false;
        out->ip[0] = 0;
        if (strcmp(state, "absent") == 0) {
            out->presence = MOS_CELL_PRESENCE_ABSENT;
            out->state = MOS_CELL_STATE_UNAVAILABLE;
        } else if (strcmp(state, "no-sim") == 0) {
            out->state = MOS_CELL_STATE_SIM_MISSING;
            out->sim_ready = false;
        } else if (strcmp(state, "detecting") == 0) {
            out->presence = MOS_CELL_PRESENCE_UNKNOWN;
            out->state = MOS_CELL_STATE_DETECTING;
        } else if (strcmp(state, "registering") == 0) {
            out->state = MOS_CELL_STATE_REGISTERING;
        } else if (strcmp(state, "timeout") == 0) {
            out->state = MOS_CELL_STATE_ERROR;
            out->reason = MOS_CELL_ERR_REG_TIMEOUT;
        } else if (strcmp(state, "denied") == 0) {
            out->state = MOS_CELL_STATE_ERROR;
            out->reason = MOS_CELL_ERR_REG_DENIED;
        } else if (strcmp(state, "off") == 0) {
            out->state = MOS_CELL_STATE_OFF;
            out->enabled = false;
        } else if (strcmp(state, "signal") == 0) {
            out->operator_name[0] = 0;
            out->data_up = true;
        } else {
            out->data_up = true;
        }
    }
    return MOS_CELL_OK;
}
int mos_cellular_set_enabled(bool on) {
    (void)on;
    return MOS_CELL_OK;
}
const char* mos_cell_state_str(mos_cell_state_t state) {
    switch (state) {
        case MOS_CELL_STATE_ONLINE: return "Online";
        case MOS_CELL_STATE_OFF: return "Off";
        case MOS_CELL_STATE_SIM_MISSING: return "No SIM";
        case MOS_CELL_STATE_REGISTERING: return "Registering";
        case MOS_CELL_STATE_UNAVAILABLE: return "No modem";
        default: return "Starting";
    }
}

/* ------------------------------------------------------ fileshare/usbdisk -- */

static bool host_share_on;

int mos_fileshare_start(void) {
    host_share_on = true;
    return MOS_FILESHARE_OK;
}
int mos_fileshare_stop(void) {
    host_share_on = false;
    return MOS_FILESHARE_OK;
}
bool mos_fileshare_running(void) { return host_share_on; }
const char* mos_fileshare_code(void) { return "4821"; }
void mos_fileshare_url(char* out, size_t cap) {
    snprintf(out, cap, "%s", host_share_on ? "http://192.168.1.77:8080" : "");
}
uint32_t mos_fileshare_requests(void) { return 3; }

void mos_usbdisk_init(void) {}
bool mos_usbdisk_supported(void) { return true; }
int mos_usbdisk_enter(void) { return MOS_USBDISK_OK; }
int mos_usbdisk_exit(void) { return MOS_USBDISK_OK; }
bool mos_usbdisk_active(void) { return false; }
mos_usbdisk_state_t mos_usbdisk_state(void) { return MOS_USBDISK_STATE_IDLE; }
int mos_usbdisk_last_error(void) { return 0; }
const char* mos_usbdisk_status_text(void) { return "USB disk mode ready"; }
bool mos_usbdisk_wait(uint32_t timeout_ms) {
    (void)timeout_ms;
    return true;
}

/* ---------------------------------------------------------------- audio -- */
static mos_audio_chip_route_t host_route = MOS_AUDIO_CHIP_ROUTE_LOCAL;
static int host_volume = 60;

/* Headphones page: the test drives the chip's side of a scan or connect. */
mos_audio_bt_list_t host_bt;
bool host_bt_manual, host_bt_mode_stuck, host_bt_playing;
int host_bt_scans, host_bt_connects;
char host_bt_address[13];
int host_audio_route_now(void) { return (int)host_route; }
int mos_audio_bt_scan(void) {
    if (host_route != MOS_AUDIO_CHIP_ROUTE_BT) return MOS_AUDIO_ENOTREADY;
    ++host_bt_scans;
    host_bt.count = 0;
    host_bt.state = MOS_AUDIO_BT_SCANNING;
    ++host_bt.revision;
    return MOS_AUDIO_OK;
}
int mos_audio_bt_connect(const char* address) {
    if (host_bt.state == MOS_AUDIO_BT_CONNECTING) return MOS_AUDIO_EBUSY;
    ++host_bt_connects;
    snprintf(host_bt_address, sizeof(host_bt_address), "%s", address);
    host_bt.state = MOS_AUDIO_BT_CONNECTING;
    ++host_bt.revision;
    return MOS_AUDIO_OK;
}
int mos_audio_bt_list(mos_audio_bt_list_t* out) {
    *out = host_bt;
    return MOS_AUDIO_OK;
}
static int volume_saves;
int host_volume_saves(void) { return volume_saves; }
int host_volume_level(void) { return host_volume; }
int mos_audio_status(mos_audio_status_t* out) {
    memset(out, 0, sizeof(*out));
    out->route = host_route;
    out->chip_mode = host_route;
    out->bt_connected = host_route == MOS_AUDIO_CHIP_ROUTE_BT && (!host_bt_manual || host_bt.connected);
    if (out->bt_connected)
        snprintf(out->bt_device, sizeof(out->bt_device), "%s",
                 host_bt_manual ? host_bt.device : "Test headphones");
    out->ready = !host_bt_mode_stuck;
    out->playing = host_bt_playing;
    out->volume = host_volume;
    out->music_rate = true;
    return MOS_AUDIO_OK;
}
int mos_audio_route(mos_audio_chip_route_t route) {
    host_route = route;
    return MOS_AUDIO_OK;
}
int mos_audio_volume_preview(int percent) {
    host_volume = percent;
    return MOS_AUDIO_OK;
}
int mos_audio_volume(int percent) {
    ++volume_saves;
    return mos_audio_volume_preview(percent);
}

/* Fake service-owned audio session for the now-playing preview stage. The
 * snapshot mirrors the real contract checks (caller zeroes + sets size and
 * version); state transitions and CALL/RING overlap follow docs/AUDIO-SESSIONS.md
 * closely enough to test the shell arbitration and avoid double resume. */
static mos_audio_session_t host_session;
static bool host_session_unavailable;
static int host_session_control_rc;
static int host_session_get_calls;
static int host_session_pause_calls;
static int host_session_resume_calls;
static int host_session_stop_calls;
static int host_session_seek_calls;
static uint32_t host_session_last_seek;
static int host_interrupt_begin_calls;
static int host_interrupt_end_calls;
static int host_interrupt_call_begin;
static int host_interrupt_call_end;
static int host_interrupt_ring_begin;
static int host_interrupt_ring_end;
static int host_interrupt_auto_resume;
static int host_legacy_pause_calls;
static int host_legacy_resume_calls;
/* Fake owned audio queue (P1-03c): the preview stage seeds a count/index and
 * may disable queue support to mimic an old/P1-03a host (queue_info reports
 * UNSUPPORTED and the shell must keep Next/Previous absent). */
static bool host_queue_supported;
static uint32_t host_queue_count;
static uint32_t host_queue_index;
static int host_session_next_calls;
static int host_session_prev_calls;

void host_audio_session_reset(void) {
    memset(&host_session, 0, sizeof(host_session));
    host_session.source = MOS_AUDIO_SOURCE_NONE;
    host_session.state = MOS_AUDIO_PLAYBACK_IDLE;
    host_session_unavailable = false;
    host_session_control_rc = 0;
    host_session_get_calls = 0;
    host_session_pause_calls = 0;
    host_session_resume_calls = 0;
    host_session_stop_calls = 0;
    host_session_seek_calls = 0;
    host_session_last_seek = 0;
    host_interrupt_begin_calls = 0;
    host_interrupt_end_calls = 0;
    host_interrupt_call_begin = 0;
    host_interrupt_call_end = 0;
    host_interrupt_ring_begin = 0;
    host_interrupt_ring_end = 0;
    host_interrupt_auto_resume = 0;
    host_legacy_pause_calls = 0;
    host_legacy_resume_calls = 0;
    host_queue_supported = true;
    host_queue_count = 0;
    host_queue_index = 0;
    host_session_next_calls = 0;
    host_session_prev_calls = 0;
}

void host_audio_session_set_queue_supported(bool supported) {
    host_queue_supported = supported;
}

void host_audio_session_set_queue(uint32_t count, uint32_t index) {
    host_queue_count = count;
    host_queue_index = index;
}

void host_audio_session_set_snapshot(uint32_t source, uint32_t state, const char* title,
                                     uint32_t position_ms, uint32_t duration_ms,
                                     uint32_t interruptions, uint32_t flags, const char* error) {
    memset(&host_session, 0, sizeof(host_session));
    host_session.source = source;
    host_session.state = state;
    host_session.position_ms = position_ms;
    host_session.duration_ms = duration_ms;
    host_session.interruptions = interruptions;
    host_session.flags = flags;
    if (interruptions) host_session.flags |= MOS_AUDIO_SESSION_FLAG_INTERRUPTED;
    else host_session.flags &= ~MOS_AUDIO_SESSION_FLAG_INTERRUPTED;
    snprintf(host_session.title, sizeof(host_session.title), "%s", title ? title : "");
    snprintf(host_session.error, sizeof(host_session.error), "%s", error ? error : "");
    host_session.revision++;
}

void host_audio_session_set_unavailable(bool unavailable) { host_session_unavailable = unavailable; }
void host_audio_session_set_control_rc(int rc) { host_session_control_rc = rc; }
void host_audio_session_set_user_paused(bool paused) {
    if (paused) {
        host_session.flags |= MOS_AUDIO_SESSION_FLAG_USER_PAUSED;
        if (host_session.state == MOS_AUDIO_PLAYBACK_PLAYING)
            host_session.state = MOS_AUDIO_PLAYBACK_PAUSED;
    } else {
        host_session.flags &= ~MOS_AUDIO_SESSION_FLAG_USER_PAUSED;
    }
}

int host_audio_session_get_calls(void) { return host_session_get_calls; }
int host_audio_session_pause_calls(void) { return host_session_pause_calls; }
int host_audio_session_resume_calls(void) { return host_session_resume_calls; }
int host_audio_session_stop_calls(void) { return host_session_stop_calls; }
int host_audio_session_seek_calls(void) { return host_session_seek_calls; }
uint32_t host_audio_session_last_seek(void) { return host_session_last_seek; }
int host_audio_session_call_begin_calls(void) { return host_interrupt_call_begin; }
int host_audio_session_call_end_calls(void) { return host_interrupt_call_end; }
int host_audio_session_ring_begin_calls(void) { return host_interrupt_ring_begin; }
int host_audio_session_ring_end_calls(void) { return host_interrupt_ring_end; }
int host_audio_session_interrupt_begin_calls(void) { return host_interrupt_begin_calls; }
int host_audio_session_interrupt_end_calls(void) { return host_interrupt_end_calls; }
int host_audio_session_auto_resume_calls(void) { return host_interrupt_auto_resume; }
int host_audio_session_interrupt_mask(void) { return (int)host_session.interruptions; }
int host_session_state(void) { return (int)host_session.state; }
int host_audio_session_flags(void) { return (int)host_session.flags; }
uint32_t host_audio_session_position(void) { return host_session.position_ms; }
int host_legacy_audio_pause_calls(void) { return host_legacy_pause_calls; }
int host_legacy_audio_resume_calls(void) { return host_legacy_resume_calls; }
int host_audio_session_next_calls(void) { return host_session_next_calls; }
int host_audio_session_prev_calls(void) { return host_session_prev_calls; }
int host_audio_queue_index(void) { return (int)host_queue_index; }

mos_result_t mos_audio_session_get(mos_audio_session_t* out, uint32_t out_size) {
    ++host_session_get_calls;
    if (!out || out_size < sizeof(mos_audio_session_t)) return MOS_ERR_INVALID;
    if (out->version != MOS_AUDIO_SESSION_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != sizeof(mos_audio_session_t) || out_size != sizeof(mos_audio_session_t))
        return MOS_ERR_INVALID;
    if (host_session_unavailable) return MOS_ERR_INVALID;
    mos_audio_session_t copy = host_session;
    copy.struct_size = out->struct_size;
    copy.version = out->version;
    copy.route = host_route == MOS_AUDIO_CHIP_ROUTE_BT ? MOS_AUDIO_ROUTE_BT : MOS_AUDIO_ROUTE_LOCAL;
    copy.volume = host_volume;
    if (copy.interruptions)
        copy.flags |= MOS_AUDIO_SESSION_FLAG_INTERRUPTED;
    else
        copy.flags &= ~MOS_AUDIO_SESSION_FLAG_INTERRUPTED;
    *out = copy;
    return MOS_OK;
}

int mos_audio_session_pause(void) {
    ++host_session_pause_calls;
    if (host_session_control_rc != 0) return host_session_control_rc;
    if (host_session.source == MOS_AUDIO_SOURCE_NONE ||
        (host_session.state != MOS_AUDIO_PLAYBACK_PLAYING &&
         host_session.state != MOS_AUDIO_PLAYBACK_PAUSED))
        return MOS_AUDIO_EINVAL;
    if (host_session.state == MOS_AUDIO_PLAYBACK_PLAYING) {
        host_session.state = MOS_AUDIO_PLAYBACK_PAUSED;
        host_session.revision++;
    }
    host_session.flags |= MOS_AUDIO_SESSION_FLAG_USER_PAUSED;
    return MOS_AUDIO_OK;
}

int mos_audio_session_resume(void) {
    ++host_session_resume_calls;
    if (host_session_control_rc != 0) return host_session_control_rc;
    if (host_session.interruptions != 0) return MOS_AUDIO_EBUSY;
    if (host_session.source == MOS_AUDIO_SOURCE_NONE) return MOS_AUDIO_EINVAL;
    if (host_session.state == MOS_AUDIO_PLAYBACK_PAUSED) {
        host_session.state = MOS_AUDIO_PLAYBACK_PLAYING;
        host_session.revision++;
    } else if (host_session.state != MOS_AUDIO_PLAYBACK_PLAYING) {
        return MOS_AUDIO_EINVAL;
    }
    host_session.flags &= ~MOS_AUDIO_SESSION_FLAG_USER_PAUSED;
    return MOS_AUDIO_OK;
}

int mos_audio_session_stop(void) {
    ++host_session_stop_calls;
    if (host_session_control_rc != 0) return host_session_control_rc;
    if (host_session.state == MOS_AUDIO_PLAYBACK_IDLE &&
        host_session.source == MOS_AUDIO_SOURCE_NONE)
        return MOS_AUDIO_EINVAL;
    host_session.state = MOS_AUDIO_PLAYBACK_IDLE;
    host_session.position_ms = 0;
    host_session.flags &= ~(MOS_AUDIO_SESSION_FLAG_USER_PAUSED | MOS_AUDIO_SESSION_FLAG_ENDED);
    host_session.revision++;
    return MOS_AUDIO_OK;
}

int mos_audio_session_seek(uint32_t position_ms) {
    ++host_session_seek_calls;
    if (host_session_control_rc != 0) return host_session_control_rc;
    if (host_session.interruptions != 0) return MOS_AUDIO_EBUSY;
    if (host_session.state != MOS_AUDIO_PLAYBACK_PLAYING &&
        host_session.state != MOS_AUDIO_PLAYBACK_PAUSED)
        return MOS_AUDIO_EINVAL;
    host_session_last_seek = position_ms;
    host_session.position_ms = position_ms;
    if (host_session.duration_ms > 0 && host_session.position_ms > host_session.duration_ms)
        host_session.position_ms = host_session.duration_ms;
    host_session.revision++;
    return MOS_AUDIO_OK;
}

int mos_audio_session_interrupt(uint32_t reason, bool begin) {
    if (reason != MOS_AUDIO_INTERRUPT_CALL && reason != MOS_AUDIO_INTERRUPT_RING &&
        reason != MOS_AUDIO_INTERRUPT_RECORD)
        return MOS_AUDIO_EINVAL;
    if (begin) {
        ++host_interrupt_begin_calls;
        if (reason == MOS_AUDIO_INTERRUPT_CALL) ++host_interrupt_call_begin;
        if (reason == MOS_AUDIO_INTERRUPT_RING) ++host_interrupt_ring_begin;
        if (host_session.interruptions & reason) return MOS_AUDIO_OK;
        const bool was_none = host_session.interruptions == 0;
        host_session.interruptions |= reason;
        host_session.flags |= MOS_AUDIO_SESSION_FLAG_INTERRUPTED;
        if (was_none && host_session.state == MOS_AUDIO_PLAYBACK_PLAYING) {
            host_session.state = MOS_AUDIO_PLAYBACK_PAUSED;
            host_session.revision++;
        } else if (was_none) {
            host_session.revision++;
        }
        return MOS_AUDIO_OK;
    }
    ++host_interrupt_end_calls;
    if (reason == MOS_AUDIO_INTERRUPT_CALL) ++host_interrupt_call_end;
    if (reason == MOS_AUDIO_INTERRUPT_RING) ++host_interrupt_ring_end;
    if (!(host_session.interruptions & reason)) return MOS_AUDIO_OK;
    host_session.interruptions &= ~reason;
    if (host_session.interruptions == 0) {
        host_session.flags &= ~MOS_AUDIO_SESSION_FLAG_INTERRUPTED;
        if (host_session.state == MOS_AUDIO_PLAYBACK_PAUSED &&
            !(host_session.flags & MOS_AUDIO_SESSION_FLAG_USER_PAUSED)) {
            host_session.state = MOS_AUDIO_PLAYBACK_PLAYING;
            ++host_interrupt_auto_resume;
        }
        host_session.revision++;
    }
    return MOS_AUDIO_OK;
}

mos_result_t mos_audio_session_queue_info(mos_audio_queue_info_t* out, uint32_t out_size) {
    if (!out || out_size < (uint32_t)sizeof(mos_audio_queue_info_t)) return MOS_ERR_INVALID;
    if (out->version != MOS_AUDIO_QUEUE_VERSION) return MOS_ERR_UNSUPPORTED;
    if (out->struct_size != (uint32_t)sizeof(mos_audio_queue_info_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    if (host_session_unavailable) return MOS_ERR_INVALID;
    if (!host_queue_supported) return MOS_ERR_UNSUPPORTED;
    mos_audio_queue_info_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.struct_size = (uint32_t)sizeof(snap);
    snap.version = MOS_AUDIO_QUEUE_VERSION;
    snap.source = host_session.source;
    snap.count = host_queue_count;
    snap.index = host_queue_index;
    *out = snap;
    return MOS_OK;
}

static int host_session_queue_step(bool next) {
    if (!host_queue_supported) return MOS_AUDIO_EUNSUPPORTED;
    if (host_queue_count == 0) return MOS_AUDIO_EUNSUPPORTED;
    if (host_session.interruptions != 0) return MOS_AUDIO_EBUSY;
    if (next ? (host_queue_index + 1 >= host_queue_count) : (host_queue_index == 0)) {
        return MOS_AUDIO_EINVAL;
    }
    host_queue_index += next ? 1u : (uint32_t)-1;
    host_session.state = MOS_AUDIO_PLAYBACK_STARTING;
    host_session.position_ms = 0;
    host_session.flags &= ~MOS_AUDIO_SESSION_FLAG_ENDED;
    host_session.revision++;
    return MOS_AUDIO_OK;
}

int mos_audio_session_next(void) {
    ++host_session_next_calls;
    if (host_session_control_rc != 0) return host_session_control_rc;
    return host_session_queue_step(true);
}

int mos_audio_session_prev(void) {
    ++host_session_prev_calls;
    if (host_session_control_rc != 0) return host_session_control_rc;
    return host_session_queue_step(false);
}

int mos_audio_ring_start(void) {
    return mos_audio_session_interrupt(MOS_AUDIO_INTERRUPT_RING, true);
}
void mos_audio_ring_stop(void) {
    (void)mos_audio_session_interrupt(MOS_AUDIO_INTERRUPT_RING, false);
}

/* Stand-ins for the W20 calls the overlay binds to (weak in the shell, strong
 * here, exactly as the real audio component would be). The session path above
 * is preferred; these remain as the legacy fallback. */
int mos_audio_pause(void) {
    ++host_legacy_pause_calls;
    printf("stub: mos_audio_pause() -> 0 (playing)\n");
    return 0;
}
int mos_audio_resume(void) {
    ++host_legacy_resume_calls;
    printf("stub: mos_audio_resume() -> 0\n");
    return 0;
}
static int host_amp_calls;
static int host_amp_last = -1;
int host_audio_amp_calls(void) { return host_amp_calls; }
int host_audio_amp_last(void) { return host_amp_last; }
int mos_audio_amp_source(mos_audio_amp_source_t source) {
    ++host_amp_calls;
    host_amp_last = (int)source;
    printf("stub: mos_audio_amp_source(%d)\n", (int)source);
    return 0;
}

/* ------------------------------------------------------- shell plumbing -- */

static lv_group_t* s_app_group;
lv_group_t* mos_input_app_group(void) {
    if (!s_app_group) s_app_group = lv_group_create();
    return s_app_group;
}
void mos_input_set_keypad_group(lv_group_t* group) { (void)group; }
void mos_input_push_key(uint32_t lv_key) { (void)lv_key; }
void mos_input_cancel_gesture(void) {}
int host_full_refresh_requests;
int host_refresh_requests;
mos_hal_refresh_t host_last_refresh;
int host_refresh_count(void) { return host_refresh_requests; }
void mos_display_request_full(void) { ++host_full_refresh_requests; }
void mos_display_request_transition(void) {}
void mos_display_set_refresh_mode(mos_hal_refresh_t mode) { (void)mode; }
void mos_display_request_refresh(mos_hal_refresh_t mode) {
    host_last_refresh = mode;
    ++host_refresh_requests;
}
void mos_display_lock(void) {}
void mos_display_unlock(void) {}

bool mos_shell_open_app(const char* app_id) {
    (void)app_id;
    ++s_open_calls;
    return true;
}
void mos_shell_home(void) { ++host_home_calls; }
void mos_shell_show_settings(void) { mos_home_show(false); mos_settings_show(true); }
void mos_shell_toast(const char* text) { (void)text; }
void mos_shell_status(const char* text) { (void)text; }
static lv_obj_t* camera_root;
lv_obj_t* mos_shell_app_root(void) {
    if(!camera_root) {
        camera_root=mos_obj(lv_screen_active());
        lv_obj_set_pos(camera_root,0,MOS_SB_H);
        lv_obj_set_size(camera_root,684,1172);
    }
    return camera_root;
}
int host_camera_error;
int host_camera_captures,host_camera_qr_fixture = 0;
int host_camera_time_valid = 1;
static int host_intents_submit_calls;
static mos_intent_t host_intents_last_intent;
static mos_result_t host_intents_submit_rc = 0; /* MOS_OK */
int host_intents_submit_call_count(void) { return host_intents_submit_calls; }
const mos_intent_t* host_intents_last_submitted(void) { return &host_intents_last_intent; }
void host_intents_reset_mock(void) { host_intents_submit_calls = 0; memset(&host_intents_last_intent, 0, sizeof(host_intents_last_intent)); host_intents_submit_rc = 0; }
void host_intents_set_submit_rc(mos_result_t rc) { host_intents_submit_rc = rc; }
#include "../../../../../services/camera/host_test/qr_fixture_image.h"
int64_t esp_timer_get_time(void) {
    static int64_t sequence;
    return (int64_t)time(NULL)*1000000+(++sequence);
}
bool mos_intents_ready(void) { return true; }
mos_result_t mos_intents_submit_app(const char* app_id, uint32_t permissions,
                                    const mos_intent_t* intent, uint32_t intent_size,
                                    uint32_t* request_id_out) {
    (void)app_id; (void)permissions; (void)intent_size;
    host_intents_submit_calls++;
    if (intent) host_intents_last_intent = *intent;
    if (request_id_out) *request_id_out = 9001;
    return host_intents_submit_rc;
}
mos_result_t mos_svc_time_snapshot(mos_local_time_snapshot_t* out, uint32_t out_size) {
    if (!out || out_size != (uint32_t)sizeof(*out)) return MOS_ERR_INVALID;
    if (out->struct_size != (uint32_t)sizeof(*out) || out->version != MOS_LOCAL_TIME_SNAPSHOT_VERSION) {
        /* still fill? real validates; mimic validation */
        return MOS_ERR_INVALID;
    }
    if (!host_camera_time_valid) {
        out->valid = 0;
        out->year = 0; out->month = 0; out->day = 0;
        return MOS_OK;
    }
    out->valid = 1;
    out->year = 2026;
    out->month = 12;
    out->day = 17;
    out->hour = 10; out->minute = 0; out->second = 0;
    out->offset_min = 0;
    out->utc_epoch = 1765968000;
    out->weekday = 4;
    return MOS_OK;
}
int mos_camera_capture(uint8_t** out) {
    host_camera_captures++;
    *out=NULL;if(host_camera_error) return host_camera_error;
    *out=malloc(640*480*2);if(!*out) return -1;
    if(host_camera_qr_fixture) {
        uint8_t* gray=malloc(640*480);
        if(!gray) {free(*out);*out=NULL;return -1;}
        qr_fixture_image(gray,qr_url,QR_URL_SIZE,8,0,0,0);
        for(int i=0;i<640*480;i++) (*out)[i*2]=(*out)[i*2+1]=gray[i];
        free(gray);return 0;
    }
    memset(*out,255,640*480*2);
    for(int y=90;y<390;y++) for(int x=100;x<540;x++)
        if((y%32)<3) {(*out)[(y*640+x)*2]=0;(*out)[(y*640+x)*2+1]=0;}
    return 0;
}
bool mos_shell_app_active(void) { return false; }
bool mos_shell_reader_open(void) { return false; }
void mos_shell_reader_close(void) {}
bool mos_shell_reader_back(void) { return false; }
bool mos_shell_reader_visible(void) { return false; }
bool mos_shell_reader_home_key(void) { return false; }
const lv_image_dsc_t* mos_shell_reader_card_art(void) { return NULL; }
bool mos_shell_reader_can_turn(void) { return false; }
bool mos_shell_reader_turn(bool next) { (void)next; return false; }
void mos_shell_start(void) {}
void mos_shell_back(void) {}
void mos_shell_system_event(mos_shell_event_t kind, const char* payload) {
    (void)kind;
    (void)payload;
}

int mos_shell_recent_apps(char ids[][48], int max) {
    static const char* recent[] = {"mp3player", "dictionary", "opencode"};
    int n = 0;
    for (int i = 0; i < 3 && n < max; ++i) {
        snprintf(ids[n], 48, "%s", recent[i]);
        n++;
    }
    return n;
}
