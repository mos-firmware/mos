/* Mos board layer: public contract (os/interfaces/mos_hal.h).
 *
 * Init order: panel power + EPDiy first (it also brings up the shared I2C bus
 * and the PCA9555), then touch, keys, gauge/frontlight, and finally a SD mount
 * attempt. Only the panel is mandatory; input/power/storage failures are
 * logged and the corresponding calls keep returning errors.
 *
 * Static allocation is used throughout except for the 1-bit framebuffer
 * (~104 KB, PSRAM) and the EPDiy/PSRAM buffers the vendor renderer owns.
 */
#include <string.h>

#include <esp_log.h>

#include "mos_board.h"
#include "mos_hal.h"
#include "mos_hal_internal.h"

#define TAG "mos_hal"

static bool s_inited;

int mos_hal_init(void) {
    if (s_inited) {
        return 0;
    }
    ESP_LOGI(TAG, "init %dx%d panel, EPDiy + TPS65185", MOS_PANEL_UI_W, MOS_PANEL_UI_H);

    mos_sleep_init();
    const int epd_rc = mos_epd_init();
    if (epd_rc != 0) {
        ESP_LOGE(TAG, "panel init failed: %d", epd_rc);
        return epd_rc;
    }

    if (mos_touch_init() != 0) {
        ESP_LOGW(TAG, "touch unavailable");
    }
    if (mos_keys_init() != 0) {
        ESP_LOGW(TAG, "keys unavailable");
    }
    mos_power_init();
    if (mos_frontlight_init() != 0) {
        ESP_LOGW(TAG, "frontlight unavailable");
    }
    if (mos_sd_mount() != 0) {
        ESP_LOGW(TAG, "no SD card mounted");
    }

    s_inited = true;
    ESP_LOGI(TAG, "board ready sd=%s battery=%d%%", mos_sd_ready() ? "ok" : "none", mos_power_battery_percent());
    return 0;
}

int mos_hal_display_size(int32_t* width, int32_t* height) {
    if (width != NULL) {
        *width = MOS_PANEL_UI_W;
    }
    if (height != NULL) {
        *height = MOS_PANEL_UI_H;
    }
    return 0;
}

mos_hal_fb_t* mos_hal_framebuffer(void) {
    return mos_epd_framebuffer();
}

int mos_hal_flush(mos_hal_refresh_t mode) {
    return mos_epd_flush(mode);
}

void mos_hal_fb_dirty_rows(int32_t y0, int32_t y1) {
    mos_epd_dirty_rows(y0, y1);
}

bool mos_hal_panel_busy(void) {
    return mos_epd_busy();
}

bool mos_hal_touch_poll(mos_hal_touch_t* out) {
    return mos_touch_poll(out);
}

bool mos_hal_key_poll(mos_hal_key_t* out) {
    return mos_key_poll(out);
}

int mos_hal_battery_percent(void) {
    return mos_power_battery_percent();
}

bool mos_hal_charging(void) {
    return mos_power_charging();
}

void mos_hal_keep_awake(bool on) {
    mos_power_keep_awake(on);
}

bool mos_hal_awake_requested(void) {
    return mos_power_awake_requested();
}

int mos_hal_battery_ma(void) {
    return mos_power_battery_ma();
}

bool mos_hal_external_power(void) {
    return mos_power_external();
}

uint32_t mos_hal_power_key_held_ms(void) {
    return mos_key_power_held_ms();
}

void mos_hal_poweroff(void) {
    mos_power_off();
}

int mos_hal_battery_mv(void) {
    return mos_power_battery_mv();
}

void mos_hal_battery_cutoff(void) {
    mos_power_battery_cutoff();
}

int mos_hal_sd_mount(void) {
    return mos_sd_mount();
}

bool mos_hal_sd_ready(void) {
    return mos_sd_ready();
}

const char* mos_hal_sd_root(void) {
    return MOS_SD_MOUNT_POINT;
}

int mos_hal_frontlight(int percent, int warmth) {
    return mos_frontlight_set(percent, warmth);
}
