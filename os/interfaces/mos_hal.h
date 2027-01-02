#pragma once
/* Board layer contract for the Mos core. Implemented by components/mos_hal. */
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MOS_HAL_REFRESH_FULL = 0,   /* GC16-class, clears ghosting */
    MOS_HAL_REFRESH_PARTIAL,    /* DU/GL16 for small changes */
    MOS_HAL_REFRESH_FAST,       /* fastest usable, may ghost */
    MOS_HAL_REFRESH_CLEAN,      /* full white then target */
} mos_hal_refresh_t;

typedef enum {
    MOS_HAL_FMT_I1 = 1,         /* 1 bit per pixel, MSB first, 0 = black */
    MOS_HAL_FMT_L8 = 2,         /* 8 bit grayscale, 0 = black */
} mos_hal_fmt_t;

typedef struct {
    uint8_t* bits;
    int32_t width;
    int32_t height;
    int32_t stride;             /* bytes per row */
    mos_hal_fmt_t format;
} mos_hal_fb_t;

typedef enum {
    MOS_HAL_TOUCH_DOWN = 0,
    MOS_HAL_TOUCH_MOVE,
    MOS_HAL_TOUCH_UP,
} mos_hal_touch_phase_t;

typedef struct {
    int32_t x, y;
    mos_hal_touch_phase_t phase;
    uint8_t fingers;
} mos_hal_touch_t;

typedef enum {
    MOS_HAL_KEY_BACK = 0,
    MOS_HAL_KEY_HOME,
    MOS_HAL_KEY_UP,
    MOS_HAL_KEY_DOWN,
    MOS_HAL_KEY_POWER,
    MOS_HAL_KEY_VOLUME_UP,
    MOS_HAL_KEY_VOLUME_DOWN,
    MOS_HAL_KEY_TOP,   /* upper side button */
    MOS_HAL_KEY_LIGHT, /* lower side (power) button */
} mos_hal_key_id_t;

typedef struct {
    mos_hal_key_id_t id;
    bool pressed;
} mos_hal_key_t;

/* Returns 0 on success. Safe to call once from app_main. */
int mos_hal_init(void);

/* Panel geometry and the buffer the UI draws into. Owned by HAL; valid after init. */
int mos_hal_display_size(int32_t* width, int32_t* height);
mos_hal_fb_t* mos_hal_framebuffer(void);

/* Submit the framebuffer; returns after the panel accepted it. */
int mos_hal_flush(mos_hal_refresh_t mode);

/* Optional hint: framebuffer rows y0..y1 (inclusive) changed since the last
 * flush. Hints accumulate until the next flush; with none, the whole frame
 * is treated as changed. Every write to the framebuffer must be reported. */
void mos_hal_fb_dirty_rows(int32_t y0, int32_t y1);

/* True while the panel is physically updating. */
bool mos_hal_panel_busy(void);
/* Exclude panel streaming while flash operations disable the instruction cache.
 * Do not hold across UI calls; release after each flash chunk. */
bool mos_hal_panel_io_lock(uint32_t timeout_ms);
void mos_hal_panel_io_unlock(void);

/* Poll input. Return true when an event was produced. */
bool mos_hal_touch_poll(mos_hal_touch_t* out);
bool mos_hal_key_poll(mos_hal_key_t* out);

/* Device state and power. */
int mos_hal_battery_percent(void);
bool mos_hal_charging(void);
void mos_hal_keep_awake(bool on);
bool mos_hal_awake_requested(void); /* the last mos_hal_keep_awake() value */
/* True while USB power is connected. With a wall charger it can turn false once
 * the battery is full. */
bool mos_hal_external_power(void);
/* Battery current: above 0 while charging, below 0 while it powers the device,
 * INT16_MIN if it cannot be read. */
int mos_hal_battery_ma(void);
/* How long the lower side (power) key has been held, 0 when it is up. A key
 * already down at boot does not count until it is released. */
uint32_t mos_hal_power_key_held_ms(void);
/* Cut the power; the lower side key turns the device on again. Close files
 * first. Waits for that key to be released. Does not return. */
void mos_hal_poweroff(void);
/* Cell voltage in mV, 0 when unknown. */
int mos_hal_battery_mv(void);
/* Empty battery: disconnect the cell so it cannot drain further. The device
 * then needs USB power to start. Does not return. */
void mos_hal_battery_cutoff(void);

typedef enum {
    MOS_HAL_WAKE_REFUSED = 0, /* something is busy; did not sleep */
    MOS_HAL_WAKE_TIMER,
    MOS_HAL_WAKE_KEY, /* a side key; its event follows from mos_hal_key_poll() */
} mos_hal_wake_t;

/* Stop the whole chip for up to max_ms or until a side key is pressed. Every
 * task freezes, so only call it with the radio off and nothing running. */
mos_hal_wake_t mos_hal_light_sleep(uint32_t max_ms);
/* Log what the light sleep since the last report used. */
void mos_hal_light_sleep_report(void);

/* Storage. Mount is idempotent; root is the app-visible SD root. */
int mos_hal_sd_mount(void);
bool mos_hal_sd_ready(void);
const char* mos_hal_sd_root(void);

/* Hand-off to USB mass storage lives in mos_hal_sd.h (it needs sdmmc types). */

/* Frontlight (0..100). Boards without one return an error. */
int mos_hal_frontlight(int percent, int warmth);

#ifdef __cplusplus
}
#endif
