/* Power and light: BQ27220 gauge, charging flag, keep-awake, shutdown pulse,
 * frontlight PWM.
 *
 * - Gauge and charger share the main I2C bus (0x55 / 0x6B).
 * - The gauge is queried at most once per second: the datasheet limits
 *   standard commands to ~2/s and the UI polls the status bar.
 * - "Charging" is inferred from a positive battery current, same as the
 *   vendor gauge wrapper (no dedicated charger IRQ on this board).
 * - Shutdown is the vendor's P13 pulse train (the PMIC latches power off).
 * - The charger gets the vendor's settings at boot; its reset defaults are not
 *   matched to this cell. Keep the values in step with the vendor's cx25601n.cc.
 */
#include <stdatomic.h>
#include <string.h>

#include <driver/gpio.h>
#include <driver/ledc.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#if defined(CONFIG_PM_ENABLE)
#include <esp_pm.h>
#endif

#include "mos_board.h"
#include "mos_hal_internal.h"

#define TAG "mos_hal.power"

#define REG_VOLTAGE 0x08
#define REG_CURRENT 0x0C

/* CX25601N REG0x1E: bits 4..3 charge state, bits 2..0 USB input state. With the
 * vendor's settings the input state often reads 0 with USB connected, so it
 * proves power is there but never that it is not. */
#define REG_CHG_STATUS1 0x1E
#define CHG_ACTIVE_MASK 0x1F
#define REG_CHG_PART_INFO 0x38
#define REG_CHG_CTRL3 0x18
#define CHG_BATFET_OFF 0x01
#define BATTERY_CRITICAL_MV 3000 /* below the shell's own shutdown levels */

#define BATTERY_EMPTY_MV 3300
#define BATTERY_FULL_MV 4300
#define CHARGING_CURRENT_MA 5

#define PWR_PULSE_INTERVAL_MS 100
#define PWR_PULSE_RETRY 50 /* 10 s */

#define FL_LEDC_MODE LEDC_LOW_SPEED_MODE
#define FL_LEDC_TIMER LEDC_TIMER_0
#define FL_CH_COOL LEDC_CHANNEL_0
#define FL_CH_WARM LEDC_CHANNEL_1
#define FL_LEDC_RES LEDC_TIMER_10_BIT
#define FL_DUTY_MAX 1023
#define FL_PWM_HZ 20000

static const uint16_t k_discharge_mv[11] = {3300, 3481, 3565, 3624, 3663, 3702,
                                            3757, 3828, 3919, 4021, 4211};

static bool s_fl_ready;
static int s_fl_percent;
static int s_fl_warmth = 50;
static int64_t s_battery_us;
static int s_battery_percent = -1;

#if defined(CONFIG_PM_ENABLE)
static esp_pm_lock_handle_t s_awake_lock;
#endif
static atomic_bool s_awake;

static esp_err_t gauge_read_u16(uint8_t reg, uint16_t* out) {
    uint8_t buf[2] = {0, 0};
    const esp_err_t err = mos_bus_read_reg(MOS_BQ27220_ADDR, reg, buf, sizeof(buf));
    if (err == ESP_OK && out != NULL) {
        *out = (uint16_t)(buf[0] | (buf[1] << 8));
    }
    return err;
}

static bool gauge_read_voltage(uint16_t* mv) {
    uint16_t raw = 0;
    if (gauge_read_u16(REG_VOLTAGE, &raw) != ESP_OK) {
        return false;
    }
    if (raw < 2500 || raw > 5000) {
        return false;
    }
    *mv = raw;
    return true;
}

static bool gauge_read_current(int16_t* ma) {
    uint16_t raw = 0;
    if (gauge_read_u16(REG_CURRENT, &raw) != ESP_OK) {
        return false;
    }
    *ma = (int16_t)raw;
    return true;
}

/* Same discharge curve the vendor firmware ships for this cell. */
static int voltage_to_percent(uint16_t mv, bool charging) {
    if (mv <= BATTERY_EMPTY_MV) {
        return 0;
    }
    if (charging) {
        if (mv >= BATTERY_FULL_MV) {
            return 100;
        }
        return (int)((mv - BATTERY_EMPTY_MV) * 100 / (BATTERY_FULL_MV - BATTERY_EMPTY_MV));
    }
    for (int i = 1; i < 11; ++i) {
        if (mv <= k_discharge_mv[i]) {
            const int span = k_discharge_mv[i] - k_discharge_mv[i - 1];
            const int offset = mv - k_discharge_mv[i - 1];
            return (i - 1) * 10 + (span > 0 ? offset * 10 / span : 0);
        }
    }
    return 100;
}

static esp_err_t charger_update(uint8_t reg, uint8_t mask, uint8_t value) {
    uint8_t cur = 0;
    esp_err_t err = mos_bus_read_reg(MOS_CX25601N_ADDR, reg, &cur, 1);
    if (err == ESP_OK) {
        cur = (uint8_t)((cur & ~mask) | value);
        err = mos_bus_write_reg(MOS_CX25601N_ADDR, reg, &cur, 1);
    }
    return err;
}

/* Registers 0x86, 0x3A and 0x46 are vendor-private and need the unlock key. */
static esp_err_t charger_private(void) {
    static const uint8_t key[] = {0x00, 0x50, 0x57, 0x44};
    static const uint8_t regs[][2] = {{0x86, 0x06}, {0x3A, 0x10}, {0x46, 0x20}};
    const uint8_t lock = 0x00;
    uint8_t state = 0;
    for (int i = 0; i < 10 && state != 0x03; ++i) {
        for (size_t k = 0; k < sizeof(key); ++k) {
            (void)mos_bus_write_reg(MOS_CX25601N_ADDR, 0x70, &key[k], 1);
        }
        (void)mos_bus_read_reg(MOS_CX25601N_ADDR, 0x70, &state, 1);
    }
    if (state == 0x03) {
        for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); ++i) {
            (void)mos_bus_write_reg(MOS_CX25601N_ADDR, regs[i][0], &regs[i][1], 1);
        }
    }
    (void)mos_bus_write_reg(MOS_CX25601N_ADDR, 0x70, &lock, 1);
    return state == 0x03 ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static void charger_init(void) {
    static const struct {
        uint8_t reg, mask, value;
    } setup[] = {
        {0x15, 0x40, 0x00}, /* no D+/D- detection: it would limit USB to 500 mA */
        {0x16, 0x10, 0x00}, /* input on */
        {0x16, 0x03, 0x00}, /* no watchdog: keep these settings */
        {0x10, 0xF0, 0xC0}, {0x11, 0x01, 0x00}, /* precharge */
        {0x12, 0xF8, 0x30}, {0x13, 0x01, 0x00}, /* stop at 60 mA */
        {0x04, 0xF8, 0xC0}, {0x05, 0x0F, 0x0D}, /* 4400 mV (440 x 10 mV) */
        {0x02, 0xC0, 0x00}, {0x03, 0x0F, 0x03}, /* 960 mA (12 x 80 mA) */
        {0x06, 0xF0, 0x00}, {0x07, 0x0F, 0x03}, /* USB limit 960 mA (48 x 20 mA) */
        {0x14, 0x05, 0x05}, /* bit 2: stop when full */
        {0x18, 0x04, 0x00}, {0x1A, 0x80, 0x80}, {0x23, 0x1C, 0x1C}, {0x24, 0x08, 0x08},
    };
    uint8_t part = 0;
    esp_err_t err = mos_bus_read_reg(MOS_CX25601N_ADDR, REG_CHG_PART_INFO, &part, 1);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "charger not answering (%s)", esp_err_to_name(err));
        return;
    }
    for (size_t i = 0; i < sizeof(setup) / sizeof(setup[0]) && err == ESP_OK; ++i) {
        err = charger_update(setup[i].reg, setup[i].mask, setup[i].value);
    }
    if (err == ESP_OK) {
        if (charger_private() != ESP_OK) {
            ESP_LOGW(TAG, "charger private registers stayed locked");
        }
        err = charger_update(0x16, 0x20, 0x20); /* charging on, last */
    }
    ESP_LOGI(TAG, "charger part 0x%02X: 4400 mV, 960 mA (%s)", part, esp_err_to_name(err));
}

static void battery_guard(void* arg);

int mos_power_init(void) {
    const esp_err_t probe = mos_bus_probe(MOS_BQ27220_ADDR, 100);
    if (probe != ESP_OK) {
        ESP_LOGW(TAG, "BQ27220 @0x%02X not answering (%s); battery unknown", MOS_BQ27220_ADDR,
                 esp_err_to_name(probe));
    }
    charger_init();
    if (xTaskCreate(battery_guard, "battery_guard", 3072, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "battery guard not started");
    }
#if defined(CONFIG_PM_ENABLE)
    const esp_err_t pm = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "mos_awake", &s_awake_lock);
    if (pm != ESP_OK) {
        ESP_LOGW(TAG, "pm lock unavailable: %s (keep_awake becomes a no-op)", esp_err_to_name(pm));
        s_awake_lock = NULL;
    }
#endif
    return 0;
}

int mos_power_battery_percent(void) {
    const int64_t now = esp_timer_get_time();
    if (s_battery_percent >= 0 && now - s_battery_us < 1000000) {
        return s_battery_percent;
    }
    s_battery_us = now;

    uint16_t mv = 0;
    if (!gauge_read_voltage(&mv)) {
        return s_battery_percent; /* keep the last good value, -1 if none */
    }
    int16_t ma = 0;
    const bool have_current = gauge_read_current(&ma);
    const bool charging = have_current && ma > CHARGING_CURRENT_MA;
    s_battery_percent = voltage_to_percent(mv, charging);
    return s_battery_percent;
}

int mos_power_battery_mv(void) {
    uint16_t mv = 0;
    return gauge_read_voltage(&mv) ? mv : 0;
}

int mos_power_battery_ma(void) {
    int16_t ma = 0;
    return gauge_read_current(&ma) ? ma : INT16_MIN;
}

bool mos_power_charging(void) {
    int16_t ma = 0;
    if (!gauge_read_current(&ma)) {
        return false;
    }
    return ma > CHARGING_CURRENT_MA;
}

void mos_power_keep_awake(bool on) {
    const bool was = atomic_exchange(&s_awake, on);
#if defined(CONFIG_PM_ENABLE)
    if (s_awake_lock == NULL || on == was) {
        return;
    }
    if (on) {
        esp_pm_lock_acquire(s_awake_lock);
    } else {
        esp_pm_lock_release(s_awake_lock);
    }
#else
    (void)was;
#endif
}

bool mos_power_awake_requested(void) {
    return atomic_load(&s_awake);
}

bool mos_power_external(void) {
    uint8_t status = 0;
    if (mos_bus_read_reg(MOS_CX25601N_ADDR, REG_CHG_STATUS1, &status, 1) == ESP_OK &&
        (status & CHG_ACTIVE_MASK) != 0) {
        return true;
    }
    return mos_power_charging();
}

/* The power key must be up before the rail drops: held, it would turn the
 * device straight back on. */
static void wait_power_key_up(void) {
    uint8_t ports[2];
    for (int i = 0; i < 200; ++i) {
        if (mos_ioexp_read_inputs(ports) == ESP_OK && (ports[1] & (1u << (MOS_IO_POWER & 7))) != 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    vTaskDelay(pdMS_TO_TICKS(100)); /* bounce */
}

/* Disconnect the cell inside the charger, as the vendor does for an empty
 * battery. Only USB power reconnects it. No effect while USB is connected. */
static esp_err_t cut_battery(void) {
    const uint8_t off = CHG_BATFET_OFF;
    return mos_bus_write_reg(MOS_CX25601N_ADDR, REG_CHG_CTRL3, &off, 1);
}

/* Pulse until the power is really gone, like the vendor. Deep sleep is not a
 * substitute: the peripheral rails stay on and empty the battery in days. If
 * the switch chip never reacts on battery, disconnect the cell instead. */
static void pulse_until_off(void) {
    for (uint32_t i = 1;; ++i) {
        const esp_err_t on = mos_ioexp_set_output(MOS_IO_PWR_PULSE, true);
        vTaskDelay(pdMS_TO_TICKS(PWR_PULSE_INTERVAL_MS));
        const esp_err_t off = mos_ioexp_set_output(MOS_IO_PWR_PULSE, false);
        vTaskDelay(pdMS_TO_TICKS(PWR_PULSE_INTERVAL_MS));
        if (i % PWR_PULSE_RETRY == 0) {
            const bool external = mos_power_external();
            ESP_LOGE(TAG, "still on after %u pulses (io %s, usb %d)", (unsigned)i,
                     esp_err_to_name(on != ESP_OK ? on : off), external);
            if (!external) {
                cut_battery();
            }
        }
    }
}

void mos_power_off(void) {
    ESP_LOGW(TAG, "shutdown requested: P13 pulse train");
    mos_frontlight_set(0, s_fl_warmth);
    wait_power_key_up();
    pulse_until_off();
}

void mos_power_battery_cutoff(void) {
    ESP_LOGE(TAG, "battery empty: disconnecting the cell");
    mos_frontlight_set(0, s_fl_warmth);
    const esp_err_t err = cut_battery();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "charger cutoff: %s; using the switch chip", esp_err_to_name(err));
    }
    pulse_until_off();
}

/* Last line of defence for the cell: works when the UI or an app hangs. */
static void battery_guard(void* arg) {
    (void)arg;
    int low = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(low ? 2000 : 10000));
        const int mv = mos_power_battery_mv();
        low = mv > 0 && mv <= BATTERY_CRITICAL_MV && !mos_power_external() ? low + 1 : 0;
        if (low >= 5) {
            mos_power_battery_cutoff();
        }
    }
}

int mos_frontlight_init(void) {
    if (s_fl_ready) {
        return 0;
    }
    const ledc_timer_config_t timer = {
        .speed_mode = FL_LEDC_MODE,
        .duty_resolution = FL_LEDC_RES,
        .timer_num = FL_LEDC_TIMER,
        .freq_hz = FL_PWM_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config: %s", esp_err_to_name(err));
        return -1;
    }

    ledc_channel_config_t ch = {
        .gpio_num = MOS_FL_COOL,
        .speed_mode = FL_LEDC_MODE,
        .channel = FL_CH_COOL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = FL_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
        .flags = {.output_invert = 0},
    };
    err = ledc_channel_config(&ch);
    if (err == ESP_OK) {
        ch.gpio_num = MOS_FL_WARM;
        ch.channel = FL_CH_WARM;
        err = ledc_channel_config(&ch);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config: %s", esp_err_to_name(err));
        return -1;
    }

    s_fl_ready = true;
    ESP_LOGI(TAG, "frontlight ready cool=%d warm=%d %d Hz", (int)MOS_FL_COOL, (int)MOS_FL_WARM, FL_PWM_HZ);
    return 0;
}

static void frontlight_apply(void) {
    if (!s_fl_ready) {
        return;
    }
    const int percent = s_fl_percent < 0 ? 0 : (s_fl_percent > 100 ? 100 : s_fl_percent);
    const int warmth = s_fl_warmth < 0 ? 0 : (s_fl_warmth > 100 ? 100 : s_fl_warmth);
    const uint32_t duty = (uint32_t)((FL_DUTY_MAX * percent * MOS_FL_MAX_OUTPUT_PERCENT) / 10000);
    const uint32_t cool_mix = (uint32_t)(2 * (100 - warmth) > 100 ? 100 : 2 * (100 - warmth));
    const uint32_t warm_mix = (uint32_t)(2 * warmth > 100 ? 100 : 2 * warmth);

    ledc_set_duty(FL_LEDC_MODE, FL_CH_COOL, duty * cool_mix / 100);
    ledc_update_duty(FL_LEDC_MODE, FL_CH_COOL);
    ledc_set_duty(FL_LEDC_MODE, FL_CH_WARM, duty * warm_mix / 100);
    ledc_update_duty(FL_LEDC_MODE, FL_CH_WARM);
}

int mos_frontlight_set(int percent, int warmth) {
    if (mos_frontlight_init() != 0) {
        return -1;
    }
    s_fl_percent = percent;
    if (warmth >= 0) {
        s_fl_warmth = warmth;
    }
    frontlight_apply();
    return 0;
}
