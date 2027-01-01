/* Real light sleep: both cores and the main clocks stop, memory is kept.
 *
 * The caller (shell_power.c) only sleeps while the sleep page is drawn, Wi-Fi
 * is stopped and nothing works in the background. Every task freezes wherever
 * it is, so the panel, the SD card and the I2C bus are taken first: no
 * transfer can be cut in half.
 *
 * Peripheral power domains stay on, so the card stays mounted and an open book
 * survives. P05 and P14 stay on as well: touch and the TPS65185 use them.
 * The ESP32-S31 clock fixes come from the vendor's s31_sleep module; ESP-IDF
 * 6.1 cannot restart the PSRAM clock reliably without them.
 *
 * A sleep that never returns would drain the battery with dead keys, so the
 * RTC watchdog resets the chip (CONFIG_ESP_SLEEP_ENABLE_RTC_WDT_IN_SLEEP) and
 * light sleep stays off until the next start; the shell then powers off early.
 */
#include <stdio.h>
#include <time.h>

#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "boards/common/power/s31_sleep/s31_sleep.h"

extern "C" {
#include "mos_board.h"
#include "mos_hal.h"
#include "mos_hal_internal.h"
}

#define TAG "mos_hal.sleep"

#define LOCK_MS 100
#define REG_REMAINING 0x10 /* mAh left */
#define REG_CURRENT 0x0C

static bool s_ready;

/* Set only while the chip sleeps; survives a reset. */
#define IN_SLEEP_MAGIC 0x6d4f5351u
static RTC_NOINIT_ATTR volatile uint32_t s_in_sleep;

/* One stay on the sleep page, from the first slice to the report. */
static struct {
    unsigned slices;
    unsigned refused;
    unsigned samples;
    int32_t current_sum;
    int32_t current_worst;
    int64_t began_us;
    int64_t asleep_us;
    int mah;
    int mv;
} s_stats;

static bool gauge(uint8_t reg, uint16_t* out) {
    uint8_t b[2];
    if (mos_bus_read_reg(MOS_BQ27220_ADDR, reg, b, sizeof(b)) != ESP_OK) return false;
    *out = (uint16_t)(b[0] | (b[1] << 8));
    return true;
}

extern "C" void mos_sleep_init(void) {
    S31SleepCaptureReset(); /* logs how far a sleep got if it ended in a reset */
    const esp_reset_reason_t reset = esp_reset_reason();
    const bool hung = reset == ESP_RST_WDT || (s_in_sleep == IN_SLEEP_MAGIC && reset != ESP_RST_POWERON);
    s_in_sleep = 0;
    s_ready = S31SleepInit() == ESP_OK && !hung;
    if (hung) ESP_LOGE(TAG, "the last light sleep ended in a reset; light sleep is off until the next start");
#ifndef MOS_LIGHT_SLEEP
    s_ready = false;
#endif
}

/* Reading the inputs clears the expander's interrupt; the line must then be
 * high, or it would wake the chip at once. */
static bool keys_idle(void) {
    uint8_t ports[2];
    for (int i = 0; i < 3; ++i) {
        if (mos_ioexp_read_inputs(ports) != ESP_OK) return false;
        vTaskDelay(1);
        if (gpio_get_level(MOS_IOEXP_INT) != 0) return gpio_get_level(MOS_AI_KEY_GPIO) != 0;
    }
    return false;
}

static mos_hal_wake_t sleep_locked(uint32_t max_ms) {
    /* A key pressed while the locks were taken. */
    if (gpio_get_level(MOS_IOEXP_INT) == 0 || gpio_get_level(MOS_AI_KEY_GPIO) == 0) {
        return MOS_HAL_WAKE_REFUSED;
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_err_t err = esp_sleep_enable_ext1_wakeup_io(1ULL << MOS_IOEXP_INT, ESP_EXT1_WAKEUP_ANY_LOW);
    if (err == ESP_OK) err = gpio_wakeup_enable(MOS_AI_KEY_GPIO, GPIO_INTR_LOW_LEVEL);
    if (err == ESP_OK) err = esp_sleep_enable_gpio_wakeup();
    if (err == ESP_OK) err = esp_sleep_enable_timer_wakeup((uint64_t)max_ms * 1000);

    mos_hal_wake_t wake = MOS_HAL_WAKE_REFUSED;
    if (err == ESP_OK) {
        const int64_t before = esp_timer_get_time();
        S31SleepBeginCycle();
        S31SleepCheckpoint(S31SleepPhase::BeforeSleep, 0);
        s_in_sleep = IN_SLEEP_MAGIC;
        err = S31SleepLightSleep(0);
        s_in_sleep = 0;
        if (err == ESP_OK) {
            s_stats.asleep_us += esp_timer_get_time() - before;
            const uint32_t keys = (1u << ESP_SLEEP_WAKEUP_EXT1) | (1u << ESP_SLEEP_WAKEUP_GPIO);
            wake = (esp_sleep_get_wakeup_causes() & keys) != 0 ? MOS_HAL_WAKE_KEY : MOS_HAL_WAKE_TIMER;
        }
        S31SleepCheckpoint(S31SleepPhase::Restored, 0);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "light sleep: %s", esp_err_to_name(err));
    gpio_wakeup_disable(MOS_AI_KEY_GPIO);
    gpio_set_intr_type(MOS_AI_KEY_GPIO, GPIO_INTR_DISABLE);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    return wake;
}

extern "C" mos_hal_wake_t mos_hal_light_sleep(uint32_t max_ms) {
    if (!s_ready || max_ms == 0) return MOS_HAL_WAKE_REFUSED;
    if (s_stats.began_us == 0) {
        uint16_t mah = 0;
        s_stats.began_us = esp_timer_get_time();
        s_stats.mah = gauge(REG_REMAINING, &mah) ? mah : -1;
        s_stats.mv = mos_power_battery_mv();
    }
    mos_hal_wake_t wake = MOS_HAL_WAKE_REFUSED;
    if (keys_idle() && mos_hal_panel_io_lock(LOCK_MS)) {
        if (mos_sd_lock()) {
            if (mos_bus_lock(LOCK_MS)) {
                wake = sleep_locked(max_ms);
                mos_bus_unlock();
            }
            mos_sd_unlock();
        }
        mos_hal_panel_io_unlock();
    }
    if (wake == MOS_HAL_WAKE_REFUSED) {
        ++s_stats.refused;
        return wake;
    }
    ++s_stats.slices;
    /* The gauge measures once a second, so its last value is from the sleep. */
    uint16_t raw = 0;
    if (wake == MOS_HAL_WAKE_TIMER && gauge(REG_CURRENT, &raw)) {
        const int32_t ma = -(int32_t)(int16_t)raw;
        s_stats.current_sum += ma;
        if (s_stats.samples++ == 0 || ma > s_stats.current_worst) s_stats.current_worst = ma;
    }
    return wake;
}

extern "C" void mos_hal_light_sleep_report(void) {
    if (s_stats.began_us == 0) return;
    uint16_t mah = 0;
    const int mah_now = gauge(REG_REMAINING, &mah) ? mah : -1;
    char line[200];
    snprintf(line, sizeof(line),
             "slept %lld of %lld s, %u slices, %u refused, %ld mA average, %ld mA worst, "
             "%d -> %d mAh, %d -> %d mV",
             (long long)(s_stats.asleep_us / 1000000),
             (long long)((esp_timer_get_time() - s_stats.began_us) / 1000000), s_stats.slices, s_stats.refused,
             (long)(s_stats.samples ? s_stats.current_sum / (int32_t)s_stats.samples : -1),
             (long)s_stats.current_worst, s_stats.mah, mah_now, s_stats.mv, mos_power_battery_mv());
    ESP_LOGI(TAG, "%s", line);
#ifdef MOS_POWER_LOG
    /* The serial port is not connected on battery: keep the numbers on the card. */
    if (mos_sd_ready()) {
        FILE* f = fopen(MOS_SD_MOUNT_POINT "/mos-power.txt", "a");
        if (f != NULL) {
            fprintf(f, "%lld %s\n", (long long)time(NULL), line);
            fclose(f);
        }
    }
#endif
    s_stats = {};
}
