/*
 * Mos core services: persisted settings, wall clock, locale.
 *
 * Contract: os/interfaces/mos_services.h
 *
 * Settings   NVS "mos" namespace, string values, committed on every set.
 *            Logical keys may be up to 63 bytes; NVS keys are limited to 15,
 *            so short safe keys are stored verbatim and longer ones as
 *            "h" + 14 hex (FNV-1a 64) — see mos_settings.h.
 * Time       System clock (SNTP via esp_netif when Wi-Fi has an IP), else the
 *            PCF8563 over the HAL's shared I2C bus (0x51), else 0. The first
 *            valid RTC read seeds the system clock so localtime_r() in the
 *            shell is correct before the network is up.
 * Locale     locale.language (default "en-US") and locale.tz_offset_min
 *            (default 0, minutes east of UTC). The offset is also applied to
 *            the process TZ so localtime_r() agrees.
 *
 * Nothing here talks to LVGL except the toast, which is delegated to the
 * shell and must be called on the UI thread.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "mos_board.h"
#include "mos_hal.h"
#include "mos_services.h"
#include "mos_settings.h"
#include "mos_shell.h"
#include "mos_time_core.h"
#include "mos_time_snapshot.h"

#define TAG "mos_svc"

/* ------------------------------------------------------------------ nvs -- */

#define MOS_NVS_NAMESPACE "mos"

static nvs_handle_t s_nvs;
static bool s_nvs_open;
static bool s_nvs_failed;

static bool ensure_nvs(void) {
    if (s_nvs_open) {
        return true;
    }
    if (s_nvs_failed) {
        return false;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* The NVS partition is shared with the vendor firmware during the
         * transition and may still hold vendor settings and BLE bonds. Do not
         * erase it to make room: report and keep running without settings. */
        ESP_LOGE(TAG,
                 "operation=settings result=nvs_needs_erase err=%s (shared NVS left untouched)",
                 esp_err_to_name(err));
        s_nvs_failed = true;
        return false;
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "operation=settings result=nvs_init_failed err=%s", esp_err_to_name(err));
        s_nvs_failed = true;
        return false;
    }

    err = nvs_open(MOS_NVS_NAMESPACE, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "operation=settings result=nvs_open_failed ns=%s err=%s", MOS_NVS_NAMESPACE,
                 esp_err_to_name(err));
        s_nvs_failed = true;
        return false;
    }
    s_nvs_open = true;
    ESP_LOGI(TAG, "settings: NVS namespace %s ready", MOS_NVS_NAMESPACE);
    return true;
}

static bool nvs_settings_get(void* ctx, const char* nvs_key, char* out, uint32_t max_bytes) {
    (void)ctx;
    if (!ensure_nvs()) {
        return false;
    }

    size_t length = 0;
    esp_err_t err = nvs_get_str(s_nvs, nvs_key, NULL, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return false; /* normal: the caller supplies the default */
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "operation=settings op=get result=nvs_error key=%s err=%s", nvs_key,
                 esp_err_to_name(err));
        return false;
    }
    if (length == 0 || length > max_bytes) {
        ESP_LOGW(TAG, "operation=settings op=get result=buffer_too_small key=%s need=%u have=%" PRIu32,
                 nvs_key, (unsigned)length, max_bytes);
        return false;
    }

    err = nvs_get_str(s_nvs, nvs_key, out, &length);
    if (err != ESP_OK) {
        out[0] = '\0';
        ESP_LOGW(TAG, "operation=settings op=get result=nvs_error key=%s err=%s", nvs_key,
                 esp_err_to_name(err));
        return false;
    }
    return true;
}

static bool nvs_settings_set(void* ctx, const char* nvs_key, const char* value) {
    (void)ctx;
    if (!ensure_nvs()) {
        return false;
    }

    esp_err_t err = nvs_set_str(s_nvs, nvs_key, value);
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "operation=settings op=set result=nvs_error key=%s err=%s", nvs_key,
                 esp_err_to_name(err));
        return false;
    }
    return true;
}

static const mos_settings_backend_t s_nvs_backend = {
    .get = nvs_settings_get,
    .set = nvs_settings_set,
};

static mos_settings_store_t s_store = {
    .backend = &s_nvs_backend,
    .ctx = NULL,
};

/* ------------------------------------------------------------- settings -- */

#define MOS_SETTING_TZ_OFFSET "locale.tz_offset_min"
#define MOS_SETTING_LANGUAGE "locale.language"
#define MOS_LANGUAGE_DEFAULT "en-US"

static bool s_language_loaded;
static char s_language[16] = MOS_LANGUAGE_DEFAULT;

static bool s_tz_loaded;
static int32_t s_tz_offset_min;
static bool s_tz_applied;
static int32_t s_tz_applied_min;

bool mos_svc_settings_get(const char* key, char* out, uint32_t max_bytes) {
    if (!mos_settings_key_valid(key) || out == NULL || max_bytes == 0) {
        ESP_LOGW(TAG, "operation=settings op=get result=invalid_argument key=%s",
                 key != NULL ? key : "(null)");
        if (out != NULL && max_bytes != 0) {
            out[0] = '\0';
        }
        return false;
    }
    if (!mos_settings_store_get(&s_store, key, out, max_bytes)) {
        /* A missing key is not an error (get_int falls back); keep it at debug. */
        ESP_LOGD(TAG, "operation=settings op=get result=not_found key=%s", key);
        return false;
    }
    return true;
}

bool mos_svc_settings_set(const char* key, const char* value) {
    if (!mos_settings_key_valid(key) || value == NULL) {
        ESP_LOGW(TAG, "operation=settings op=set result=invalid_argument key=%s",
                 key != NULL ? key : "(null)");
        return false;
    }
    const size_t length = strnlen(value, MOS_SETTINGS_VALUE_MAX + 1);
    if (length > MOS_SETTINGS_VALUE_MAX) {
        ESP_LOGW(TAG, "operation=settings op=set result=value_too_long key=%s", key);
        return false;
    }
    if (!mos_settings_store_set(&s_store, key, value)) {
        ESP_LOGW(TAG, "operation=settings op=set result=failed key=%s", key);
        return false;
    }

    /* Drop cached views so the next read sees the new value. */
    if (strcmp(key, MOS_SETTING_LANGUAGE) == 0) {
        s_language_loaded = false;
    } else if (strcmp(key, MOS_SETTING_TZ_OFFSET) == 0) {
        s_tz_loaded = false;
    }
    ESP_LOGD(TAG, "operation=settings op=set result=ok key=%s len=%u", key, (unsigned)length);
    return true;
}

int32_t mos_svc_settings_get_int(const char* key, int32_t fallback) {
    if (!mos_settings_key_valid(key)) {
        ESP_LOGW(TAG, "operation=settings op=get_int result=invalid_key key=%s",
                 key != NULL ? key : "(null)");
        return fallback;
    }
    return mos_settings_store_get_int(&s_store, key, fallback);
}

bool mos_svc_settings_set_int(const char* key, int32_t value) {
    if (!mos_settings_key_valid(key)) {
        ESP_LOGW(TAG, "operation=settings op=set_int result=invalid_key key=%s",
                 key != NULL ? key : "(null)");
        return false;
    }
    if (!mos_settings_store_set_int(&s_store, key, value)) {
        ESP_LOGW(TAG, "operation=settings op=set_int result=failed key=%s", key);
        return false;
    }
    if (strcmp(key, MOS_SETTING_TZ_OFFSET) == 0) {
        s_tz_loaded = false;
    }
    return true;
}

/* --------------------------------------------------------------- locale -- */

#define MOS_TZ_OFFSET_MAX_MIN (14 * 60)

static int32_t clamp_tz(int32_t minutes) {
    if (minutes > MOS_TZ_OFFSET_MAX_MIN) {
        return MOS_TZ_OFFSET_MAX_MIN;
    }
    if (minutes < -MOS_TZ_OFFSET_MAX_MIN) {
        return -MOS_TZ_OFFSET_MAX_MIN;
    }
    return minutes;
}

/* POSIX TZ has the opposite sign: east of UTC is a negative offset. Applying
 * it keeps localtime_r() (the shell status bar) and mos_svc_local_time() in
 * agreement. */
static void apply_timezone(int32_t offset_min) {
    char tz[16];
    if (offset_min == 0) {
        snprintf(tz, sizeof(tz), "UTC0");
    } else {
        const char sign = offset_min > 0 ? '-' : '+';
        const int32_t abs_min = offset_min > 0 ? offset_min : -offset_min;
        if (abs_min % 60 == 0) {
            snprintf(tz, sizeof(tz), "UTC%c%d", sign, (int)(abs_min / 60));
        } else {
            snprintf(tz, sizeof(tz), "UTC%c%d:%02d", sign, (int)(abs_min / 60), (int)(abs_min % 60));
        }
    }
    setenv("TZ", tz, 1);
    tzset();
    s_tz_applied = true;
    s_tz_applied_min = offset_min;
}

/* Read the persisted offset without touching process TZ. The app snapshot uses
 * this so a query has no libc global side effects. */
static int32_t timezone_offset_value(void) {
    if (!s_tz_loaded) {
        s_tz_offset_min = clamp_tz(mos_settings_store_get_int(&s_store, MOS_SETTING_TZ_OFFSET, 0));
        s_tz_loaded = true;
    }
    return s_tz_offset_min;
}

static int32_t timezone_offset(void) {
    const int32_t offset = timezone_offset_value();
    if (!s_tz_applied || s_tz_applied_min != offset) {
        apply_timezone(offset);
    }
    return offset;
}

static bool language_valid(const char* text) {
    if (text == NULL) {
        return false;
    }
    const size_t length = strnlen(text, sizeof(s_language));
    if (length < 2 || length >= sizeof(s_language)) {
        return false;
    }
    for (size_t i = 0; i < length; ++i) {
        const char c = text[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '_') {
            continue;
        }
        return false;
    }
    return true;
}

const char* mos_svc_language(void) {
    if (!s_language_loaded) {
        char value[sizeof(s_language)];
        if (mos_settings_store_get(&s_store, MOS_SETTING_LANGUAGE, value, sizeof(value)) &&
            language_valid(value)) {
            memcpy(s_language, value, sizeof(s_language));
        } else {
            memcpy(s_language, MOS_LANGUAGE_DEFAULT, sizeof(MOS_LANGUAGE_DEFAULT));
        }
        s_language_loaded = true;
    }
    return s_language;
}

/* ----------------------------------------------------------------- rtc --- */

#define MOS_RTC_ADDRESS 0x51
#define MOS_RTC_REG_SECONDS 0x02
#define MOS_RTC_ABSENT_RETRY_US (30LL * 1000 * 1000)

static i2c_master_dev_handle_t s_rtc;
static SemaphoreHandle_t s_rtc_lock;
static StaticSemaphore_t s_rtc_lock_storage;
static bool s_rtc_probed;
static int64_t s_rtc_retry_at_us;
static int64_t s_rtc_log_at_us;

/* The status bar polls every 15 s; an absent RTC must not log every attempt. */
static bool rtc_log_now(int64_t now_us) {
    if (now_us < s_rtc_log_at_us) {
        return false;
    }
    s_rtc_log_at_us = now_us + 10LL * 60 * 1000 * 1000;
    return true;
}

static SemaphoreHandle_t rtc_lock(void) {
    if (s_rtc_lock == NULL) {
        s_rtc_lock = xSemaphoreCreateMutexStatic(&s_rtc_lock_storage);
    }
    return s_rtc_lock;
}

/* Attaches to the bus mos_hal owns; does not create or reconfigure it. */
static bool rtc_ready(void) {
    if (s_rtc != NULL) {
        return true;
    }
    const int64_t now_us = esp_timer_get_time();
    if (s_rtc_probed && now_us < s_rtc_retry_at_us) {
        return false;
    }
    s_rtc_probed = true;
    s_rtc_retry_at_us = now_us + MOS_RTC_ABSENT_RETRY_US;

    i2c_master_bus_handle_t bus = NULL;
    esp_err_t err = i2c_master_get_bus_handle(MOS_I2C_PORT, &bus);
    if (err != ESP_OK || bus == NULL) {
        if (rtc_log_now(now_us)) {
            ESP_LOGW(TAG, "rtc: shared i2c bus not ready (%s); clock waits for SNTP",
                     esp_err_to_name(err));
        }
        return false;
    }
    err = i2c_master_probe(bus, MOS_RTC_ADDRESS, 100);
    if (err != ESP_OK) {
        if (rtc_log_now(now_us)) {
            ESP_LOGW(TAG, "rtc: PCF8563 @0x%02X not reachable (%s); clock waits for SNTP",
                     MOS_RTC_ADDRESS, esp_err_to_name(err));
        }
        return false;
    }

    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = MOS_RTC_ADDRESS,
        .scl_speed_hz = MOS_I2C_HZ,
        .scl_wait_us = 10000,
    };
    i2c_master_dev_handle_t device = NULL;
    err = i2c_master_bus_add_device(bus, &config, &device);
    if (err != ESP_OK || device == NULL) {
        ESP_LOGW(TAG, "rtc: add device failed (%s)", esp_err_to_name(err));
        return false;
    }
    s_rtc = device;
    ESP_LOGI(TAG, "rtc: PCF8563 @0x%02X on i2c port %d", MOS_RTC_ADDRESS, MOS_I2C_PORT);
    return true;
}

static int bcd_to_dec(uint8_t value) {
    return (value >> 4) * 10 + (value & 0x0F);
}

static bool rtc_read_utc(int64_t* out_epoch) {
    if (out_epoch == NULL || !rtc_ready()) {
        return false;
    }
    SemaphoreHandle_t lock = rtc_lock();
    if (lock == NULL || xSemaphoreTake(lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return false;
    }
    const uint8_t reg = MOS_RTC_REG_SECONDS;
    uint8_t raw[7] = {0};
    const esp_err_t err = i2c_master_transmit_receive(s_rtc, &reg, 1, raw, sizeof(raw), 100);
    xSemaphoreGive(lock);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "rtc: read failed (%s)", esp_err_to_name(err));
        return false;
    }

    /* Bit 7 of the seconds register is VL: the oscillator stopped (dead
     * battery or first power-on), so the calendar cannot be trusted. */
    if ((raw[0] & 0x80) != 0) {
        ESP_LOGW(TAG, "rtc: VL set (oscillator stopped); calendar untrusted");
        return false;
    }

    const int second = bcd_to_dec(raw[0] & 0x7F);
    const int minute = bcd_to_dec(raw[1] & 0x7F);
    const int hour = bcd_to_dec(raw[2] & 0x3F);
    const int day = bcd_to_dec(raw[3] & 0x3F);
    const int month = bcd_to_dec(raw[5] & 0x1F);
    /* The century bit is unreliable after a battery swap; the vendor tree
     * also pins the calendar to 2000..2099. */
    const int year = 2000 + bcd_to_dec(raw[6]);

    if (!mos_time_from_civil(year, month, day, hour, minute, second, out_epoch)) {
        ESP_LOGW(TAG, "rtc: calendar out of range %04d-%02d-%02d %02d:%02d:%02d", year, month, day,
                 hour, minute, second);
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------- clock -- */

#define MOS_TIME_PLAUSIBLE_MIN 1700000000LL /* 2023-11-14: earlier means unset */

static bool system_time_plausible(int64_t epoch) {
    return epoch >= MOS_TIME_PLAUSIBLE_MIN;
}

static int64_t system_epoch(void) {
    struct timeval tv = {0};
    if (gettimeofday(&tv, NULL) != 0) {
        return 0;
    }
    return (int64_t)tv.tv_sec;
}

static void seed_system_clock(int64_t epoch) {
    struct timeval tv = {
        .tv_sec = (time_t)epoch,
        .tv_usec = 0,
    };
    if (settimeofday(&tv, NULL) == 0) {
        ESP_LOGI(TAG, "time: system clock seeded from RTC (%" PRId64 ")", epoch);
    } else {
        ESP_LOGW(TAG, "time: settimeofday from RTC failed");
    }
}

/* ---------------------------------------------------------------- sntp --- */

static bool s_sntp_started;
static bool s_wifi_had_ip;

static void sntp_synced(struct timeval* tv) {
    /* Runs on the lwIP/event task: log cached values only, never NVS or tzset. */
    const int32_t offset = s_tz_loaded ? s_tz_offset_min : 0;
    ESP_LOGI(TAG, "time: SNTP synced (%" PRId64 "), tz=%" PRId32 " min", (int64_t)tv->tv_sec,
             offset);
}

static bool wifi_has_ip(void) {
    esp_netif_t* sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta == NULL || !esp_netif_is_netif_up(sta)) {
        return false;
    }
    esp_netif_ip_info_t info = {0};
    if (esp_netif_get_ip_info(sta, &info) != ESP_OK) {
        return false;
    }
    return info.ip.addr != 0;
}

/* Cheap: esp_netif_sntp_init() only starts the client task (it does not wait
 * for a sync). Called from mos_svc_time(), which the status bar polls every
 * 15 s. */
static void sntp_poll(void) {
    const bool up = wifi_has_ip();
    if (up && !s_sntp_started) {
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        config.sync_cb = sntp_synced;
        const esp_err_t err = esp_netif_sntp_init(&config);
        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
            s_sntp_started = true;
            ESP_LOGI(TAG, "time: SNTP started (pool.ntp.org)");
        } else {
            ESP_LOGW(TAG, "time: SNTP init failed (%s)", esp_err_to_name(err));
        }
    } else if (up && s_sntp_started && !s_wifi_had_ip) {
        /* Reconnected: kick the client now instead of waiting a full poll
         * interval. Not fatal when it fails. */
        (void)esp_netif_sntp_start();
    }
    s_wifi_had_ip = up;
}

int64_t mos_svc_time(void) {
    mos_svc_init();
    sntp_poll();

    const int64_t now = system_epoch();
    if (system_time_plausible(now)) {
        return now;
    }

    /* Before the first SNTP sync the RTC is the only wall clock; seed the
     * system clock once so localtime_r() and the ABI time_epoch() agree. */
    int64_t rtc_epoch = 0;
    /* A PCF8563 that was never set can keep running from 2000-01-01 with VL
     * clear; treat that like no clock rather than stamping user data with it. */
    if (rtc_read_utc(&rtc_epoch) && system_time_plausible(rtc_epoch)) {
        seed_system_clock(rtc_epoch);
        return rtc_epoch;
    }
    return 0;
}

int64_t mos_svc_local_time(void) {
    const int64_t utc = mos_svc_time();
    if (utc <= 0) {
        return 0;
    }
    return utc + (int64_t)timezone_offset() * 60;
}

bool mos_svc_format_clock(int64_t epoch_utc, int32_t tz_offset_min, bool clock24, char* out,
                          uint32_t max_bytes) {
    return mos_time_format_clock(epoch_utc, clamp_tz(tz_offset_min), clock24, out, max_bytes);
}

mos_result_t mos_svc_time_snapshot(mos_local_time_snapshot_t* out, uint32_t out_size) {
    /* Validate before sampling so invalid requests read neither clock nor
     * persisted settings and leave the caller buffer untouched. */
    if (out == NULL || out_size < (uint32_t)sizeof(mos_local_time_snapshot_t)) {
        return MOS_ERR_INVALID;
    }
    if (out->version != MOS_LOCAL_TIME_SNAPSHOT_VERSION) {
        return MOS_ERR_UNSUPPORTED;
    }
    if (out->struct_size != (uint32_t)sizeof(mos_local_time_snapshot_t) ||
        out->struct_size != out_size) {
        return MOS_ERR_INVALID;
    }
    /* Sample once: one UTC read and one persisted/defaulted/clamped offset. */
    const int64_t utc = mos_svc_time();
    const int32_t offset = timezone_offset_value();
    return mos_time_snapshot_build(utc, offset, out, out_size);
}

/* --------------------------------------------------------------- public -- */

static bool s_ready;

void mos_svc_init(void) {
    if (s_ready) {
        return;
    }
    /* Re-entry is harmless: every step is idempotent and the flag is set at
     * the end, so two tasks racing here only repeat cheap work. */
    const bool nvs = ensure_nvs();
    /* Restore the saved light before runtime/firmware validation. The shell
     * later loads its controls from the same settings without a dark boot gap. */
    int32_t light = mos_svc_settings_get_int("display.frontlight", 0);
    int32_t warmth = mos_svc_settings_get_int("display.frontlight_warmth", 30);
    if (light < 0) light = 0;
    if (light > 100) light = 100;
    if (warmth < 0) warmth = 0;
    if (warmth > 100) warmth = 100;
    if (mos_hal_frontlight(light, warmth) == 0)
        ESP_LOGI(TAG, "frontlight restored early brightness=%" PRId32 " warmth=%" PRId32, light, warmth);
    const bool rtc = rtc_ready();
    (void)timezone_offset();
    (void)mos_svc_language();

    ESP_LOGI(TAG, "services ready nvs=%d rtc=%d language=%s tz=%" PRId32 "min", nvs, rtc,
             mos_svc_language(), timezone_offset());
    ESP_LOGW(TAG, "keyboard: physical BLE HID host unavailable (later workstream); poll returns no events");
    s_ready = true;
}

void mos_svc_toast(const char* text) { mos_shell_toast(text); }

void mos_svc_keep_awake(bool on) { mos_hal_keep_awake(on); }

bool mos_svc_keyboard_poll(mos_key_event_t* out) {
    if (out != NULL) {
        out->key = MOS_KEY_NONE;
        out->mods = 0;
        out->text = NULL;
    }
    return false;
}
