/* Parallel e-paper panel: ED047TC2 / E0470A14-AF via EPDiy + TPS65185.
 *
 * The vendor EPDiy sources (main/boards/common/display/epdiy) are compiled into
 * this component unchanged; this file supplies the board definition they call
 * into (bus pins, TPS power sequencing through the PCA9555 latch) and the Mos
 * framebuffer contract:
 *
 *   - UI view is 684x1216 portrait, 1 bit per pixel, MSB first, 0 = black.
 *   - Native EPDiy buffer is 1216x684 landscape, 4 bpp (0x0 black .. 0xF white).
 *   - Mapping (same as the vendor UI):  native_x = ui_y, native_y = 683 - ui_x.
 *
 * Refresh modes and what they are expected to do:
 *   FULL    GC16 full-screen refresh, no diff crop            (vendor-equivalent)
 *   PARTIAL 14-phase DU, whole-page black equalization         (vendor fast profile)
 *   FAST    same as PARTIAL
 * The vendor's balanced profile uses 20-phase DU; on the 470 the 14-phase
 * table showed no visible ghosting between the periodic FULL passes and cut
 * ~90 ms per update (2026-12-17 calculator test).
 *   CLEAN   physical white clear, then GC16 from white         (vendor clear path)
 * The Mos framebuffer is 1 bit, so every target pixel is black or white. The
 * vendor drives ordinary updates with DU and only switches to GL16 when it
 * writes intermediate grays, which Mos never does; GL16 here cost 48 phases
 * (~690 ms) for the same result. Panel time is phases x ~14 ms regardless of
 * how much changed: EPDiy clocks every line on every phase.
 */
#include <stdint.h>
#include <string.h>

#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#if defined(CONFIG_PM_ENABLE)
#include <esp_pm.h>
#endif

#include "boards/common/display/epdiy/epd_highlevel.h"
#include "boards/common/display/epdiy/epdiy.h"
#include "boards/common/display/epdiy/output_lcd/lcd_driver.h"
#include "boards/common/display/epdiy/panel/epd_board.h"
#include "boards/common/display/epdiy/waveforms/my_waveform.h"
#include "mos_board.h"
#include "mos_fb_convert.h"
#include "mos_hal_internal.h"

#define TAG "mos_hal.epd"

/* 684 px is not byte aligned: 86 bytes minimal, 88 keeps 4-byte rows. The
 * public struct carries the stride explicitly for this reason. */
#define MOS_FB_STRIDE 88

/* TPS65185 registers used here */
#define TPS_REG_ENABLE 0x01
#define TPS_REG_VCOM1 0x03
#define TPS_REG_VCOM2 0x04
#define TPS_REG_INT1 0x07
#define TPS_REG_INT2 0x08
#define TPS_REG_UPSEQ0 0x09
#define TPS_REG_UPSEQ1 0x0A
#define TPS_REG_PG 0x0F
#define TPS_REG_REVID 0x10

#define TPS_BIT_VCOM (1u << MOS_IO_VCOM_CTRL)
#define TPS_BIT_PWRUP (1u << MOS_IO_PWRUP)
#define TPS_BIT_WAKEUP (1u << MOS_IO_WAKEUP)
#define TPS_BIT_PWRGOOD (1u << MOS_IO_PWR_GOOD)
#define TPS_BITS_OUT (TPS_BIT_VCOM | TPS_BIT_PWRUP | TPS_BIT_WAKEUP)

#if defined(MOS_HAL_SELFTEST) && MOS_HAL_SELFTEST
#define MOS_HAL_SELFTEST_ENABLED 1
#else
#define MOS_HAL_SELFTEST_ENABLED 0
#endif

#if defined(MOS_EPD_IRQ_DIAG) && MOS_EPD_IRQ_DIAG
#define MOS_EPD_IRQ_DIAG_ENABLED 1
#else
#define MOS_EPD_IRQ_DIAG_ENABLED 0
#endif
#if defined(MOS_EPD_IRQ_CONTAIN) && MOS_EPD_IRQ_CONTAIN
#define MOS_EPD_IRQ_CONTAIN_ENABLED 1
#else
#define MOS_EPD_IRQ_CONTAIN_ENABLED 0
#endif

static int s_vcom_mv = MOS_TPS_VCOM_MV;
static bool s_tps_ok;
static bool s_panel_ready;
static bool s_first_poweron_done;
static volatile bool s_flushing;

static EpdiyHighlevelState s_hl;
static mos_hal_fb_t s_fb = {
    .bits = NULL,
    .width = MOS_PANEL_UI_W,
    .height = MOS_PANEL_UI_H,
    .stride = MOS_FB_STRIDE,
    .format = MOS_HAL_FMT_I1,
};

/* UI rows changed since the last flush (mos_hal_fb_dirty_rows); the native
 * buffer already holds every other row. -1 = no hint: convert everything. */
static portMUX_TYPE s_dirty_mux = portMUX_INITIALIZER_UNLOCKED;
static int32_t s_dirty_y0 = -1;
static int32_t s_dirty_y1 = -1;
static bool s_native_valid;

static SemaphoreHandle_t s_flush_mu;
static StaticSemaphore_t s_flush_mu_storage;

#if defined(CONFIG_PM_ENABLE)
/* Only built with esp_pm on (the opt-in os/sdkconfig.wifi-parity profile).
 * Mirrors the vendor PowerCpuWorkHold(PowerCpuState::Special) around a
 * refresh: CPU pinned at its maximum frequency and no automatic light sleep
 * for the whole waveform, so LCD bounce refills keep their timing. Created
 * on the first flush under s_flush_mu; NULL means "no hold". */
static esp_pm_lock_handle_t s_flush_cpu_lock;
static esp_pm_lock_handle_t s_flush_sleep_lock;
static bool s_flush_locks_tried;

static void flush_pm_hold(bool on) {
    if (!s_flush_locks_tried) {
        s_flush_locks_tried = true;
        esp_err_t err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "mos_epd_cpu", &s_flush_cpu_lock);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "epd cpu pm lock unavailable: %s", esp_err_to_name(err));
            s_flush_cpu_lock = NULL;
        }
        err = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "mos_epd_sleep", &s_flush_sleep_lock);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "epd sleep pm lock unavailable: %s", esp_err_to_name(err));
            s_flush_sleep_lock = NULL;
        }
    }
    if (on) {
        if (s_flush_sleep_lock != NULL) {
            esp_pm_lock_acquire(s_flush_sleep_lock);
        }
        if (s_flush_cpu_lock != NULL) {
            esp_pm_lock_acquire(s_flush_cpu_lock);
        }
    } else {
        if (s_flush_cpu_lock != NULL) {
            esp_pm_lock_release(s_flush_cpu_lock);
        }
        if (s_flush_sleep_lock != NULL) {
            esp_pm_lock_release(s_flush_sleep_lock);
        }
    }
}
#endif

/* --------------------------------------------------------------------- */
/* TPS65185 register access                                              */
/* --------------------------------------------------------------------- */

/* The TPS clock-stretches while its boost converters come up; the vendor
 * allows 1 s for every TPS register access. 100 ms times out mid-sequence. */
#define TPS_IO_TIMEOUT_MS 1000

static esp_err_t tps_write(int reg, uint8_t value) {
    const uint8_t v = value;
    return mos_bus_write_reg_to(MOS_TPS_ADDR, (uint8_t)reg, &v, 1, TPS_IO_TIMEOUT_MS);
}

static esp_err_t tps_read(int reg, uint8_t* out) {
    /* STOP-separated read; see mos_bus_read_reg_stop(). */
    return mos_bus_read_reg_stop_to(MOS_TPS_ADDR, (uint8_t)reg, out, 1, TPS_IO_TIMEOUT_MS);
}

/* --------------------------------------------------------------------- */
/* Board definition for EPDiy                                            */
/* --------------------------------------------------------------------- */

static const gpio_num_t k_epd_bus_pins[] = {
    MOS_EPD_D0,  MOS_EPD_D1,  MOS_EPD_D2,   MOS_EPD_D3,   MOS_EPD_D4,   MOS_EPD_D5,
    MOS_EPD_D6,  MOS_EPD_D7,  MOS_EPD_XCL,  MOS_EPD_XLE,  MOS_EPD_XOE,  MOS_EPD_XSTL,
    MOS_EPD_SPV, MOS_EPD_CKV, MOS_EPD_MODE, MOS_EPD_BORDER,
};

static void release_gpio_holds(void) {
    for (size_t i = 0; i < sizeof(k_epd_bus_pins) / sizeof(k_epd_bus_pins[0]); ++i) {
        gpio_hold_dis(k_epd_bus_pins[i]);
    }
    const gpio_num_t others[] = {
        MOS_I2C_SDA, MOS_I2C_SCL, MOS_FL_COOL, MOS_FL_WARM, MOS_SD_CLK, MOS_SD_CMD,
        MOS_SD_D0,   MOS_SD_D1,   MOS_SD_D2,   MOS_SD_D3,
    };
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); ++i) {
        gpio_hold_dis(others[i]);
    }
}

static void lcd_init_from_display(void) {
    const EpdDisplay_t* display = epd_get_display();
    const LcdEpdConfig_t config = {
        .pixel_clock = display->bus_speed * 1000 * 1000,
        .ckv_high_time = 60,
        .line_front_porch = 4,
        .le_high_time = 9,
        .bus_width = display->bus_width,
        .bus =
            {
                .data = {MOS_EPD_D0, MOS_EPD_D1, MOS_EPD_D2, MOS_EPD_D3, MOS_EPD_D4, MOS_EPD_D5, MOS_EPD_D6,
                         MOS_EPD_D7, MOS_EPD_D7, MOS_EPD_D7, MOS_EPD_D7, MOS_EPD_D7, MOS_EPD_D7, MOS_EPD_D7,
                         MOS_EPD_D7, MOS_EPD_D7},
                .clock = MOS_EPD_XCL,
                .ckv = MOS_EPD_CKV,
                .start_pulse = MOS_EPD_XSTL,
                .leh = MOS_EPD_XLE,
                .stv = MOS_EPD_SPV,
            },
        .dummy_clocks_after_data = 10, /* E0470A14-AF 6.3.1 */
        .white_border_pixels = 0,
    };
    epd_lcd_init(&config, display->width, display->height);
}

static void ana_sw_set(bool high) {
    /* Level first, then direction: a momentary low on GPIO36 drops USB. */
    gpio_reset_pin(MOS_ANA_SW);
    gpio_set_level(MOS_ANA_SW, high ? 1 : 0);
    gpio_set_direction(MOS_ANA_SW, GPIO_MODE_OUTPUT);
}

static void board_init(uint32_t epd_row_width) {
    (void)epd_row_width;
    release_gpio_holds();

    if (mos_bus_init() != ESP_OK) {
        ESP_LOGE(TAG, "i2c bus init failed");
        return;
    }
    if (mos_ioexp_init() != ESP_OK) {
        ESP_LOGE(TAG, "expander unavailable; panel power cannot be enabled");
    } else {
        /* P14 was possibly cut on deep sleep: let the rail settle first. */
        vTaskDelay(pdMS_TO_TICKS(MOS_TPS_RAIL_SETTLE_MS));
    }
    ana_sw_set(true);

    /* Expander interrupt pin: unused (keys are polled), but keep it defined. */
    gpio_config_t irq = {
        .pin_bit_mask = 1ULL << MOS_IOEXP_INT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&irq);

    /* Control pins before the LCD peripheral takes the data bus. */
    const gpio_num_t ctrl[] = {MOS_EPD_XOE, MOS_EPD_MODE, MOS_EPD_BORDER};
    for (size_t i = 0; i < sizeof(ctrl) / sizeof(ctrl[0]); ++i) {
        gpio_reset_pin(ctrl[i]);
        gpio_set_direction(ctrl[i], GPIO_MODE_OUTPUT);
        gpio_set_level(ctrl[i], 0);
    }

    lcd_init_from_display();
    ESP_LOGI(TAG, "init %dx%d bus=%d pclk=%dMHz tps=i2c%s",
             epd_get_display()->width, epd_get_display()->height, epd_get_display()->bus_width,
             epd_get_display()->bus_speed, mos_ioexp_ready() ? "ok" : "FAIL");
}

static void board_deinit(void) {
    gpio_set_level(MOS_EPD_XOE, 0);
    gpio_set_level(MOS_EPD_MODE, 0);
    gpio_set_direction(MOS_EPD_XOE, GPIO_MODE_INPUT);
    gpio_set_direction(MOS_EPD_MODE, GPIO_MODE_INPUT);
    epd_lcd_deinit();
}

static esp_err_t set_ctrl_with_tps(epd_ctrl_state_t* state, const epd_ctrl_state_t* mask, uint8_t tps_mask,
                                   uint8_t tps_value) {
    if (mask->ep_output_enable) {
        gpio_set_level(MOS_EPD_XOE, state->ep_output_enable ? 1 : 0);
    }
    if (mask->ep_mode) {
        gpio_set_level(MOS_EPD_MODE, state->ep_mode ? 1 : 0);
    }
    if (tps_mask == 0) {
        return ESP_OK;
    }
    /* VCOM_CTRL/PWRUP/WAKEUP all live on expander port 0: one write keeps the
     * sequence timing the TPS65185 datasheet asks for. */
    return mos_ioexp_update(0, tps_mask, tps_value);
}

static void board_set_ctrl(epd_ctrl_state_t* state, const epd_ctrl_state_t* const mask) {
    set_ctrl_with_tps(state, mask, 0, 0);
}

/* PWR_GOOD as the expander sees it. Waiting for both levels makes the power-up
 * sequence deterministic: at boot the TPS may still hold the rails up from the
 * previous firmware, and a "power good" read left over from that state makes the
 * PWRUP edge meaningless (the TPS then NACKs the first ENABLE write). */
static bool tps_wait_pg(bool high, uint32_t timeout_ms) {
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        uint8_t ports[2] = {0, 0};
        if (mos_ioexp_read_inputs(ports) == ESP_OK &&
            (((ports[0] & TPS_BIT_PWRGOOD) != 0) == high)) {
            return true;
        }
        if (esp_timer_get_time() >= deadline) {
            return false;
        }
        vTaskDelay(1);
    }
}

/* Datasheet 8.4: PWRUP/VCOM low, then WAKEUP low, then wait >= 100 ms. */
static bool tps_force_sleep(void) {
    if (!mos_ioexp_ready()) {
        return false;
    }
    if (mos_ioexp_update(0, TPS_BIT_VCOM | TPS_BIT_PWRUP, 0) != ESP_OK) {
        return false;
    }
    esp_rom_delay_us(12);
    if (mos_ioexp_update(0, TPS_BIT_WAKEUP, 0) != ESP_OK) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(120));
    return true;
}

static bool tps_poweron_once(epd_ctrl_state_t* state, const epd_ctrl_state_t* mask) {
    /* 1) PWRUP low, WAKEUP high -> STANDBY, I2C reachable. */
    if (set_ctrl_with_tps(state, mask, TPS_BITS_OUT, TPS_BIT_WAKEUP) != ESP_OK) {
        ESP_LOGE(TAG, "TPS standby select failed");
        return false;
    }
    esp_rom_delay_us(MOS_TPS_WAKEUP_DELAY_US);

    /* Rails must be down before PWRUP rises, or PWR_GOOD is a stale high and
     * the ENABLE write lands in the middle of the boost sequence. */
    if (!tps_wait_pg(false, 250)) {
        ESP_LOGW(TAG, "TPS PG still high in standby; forcing a power-down");
        if (!tps_force_sleep()) {
            return false;
        }
        esp_rom_delay_us(MOS_TPS_WAKEUP_DELAY_US);
        if (!tps_wait_pg(false, 250)) {
            ESP_LOGW(TAG, "TPS PG still high after power-down; continuing");
        }
    }

    if (mos_bus_probe(MOS_TPS_ADDR, 50) != ESP_OK) {
        ESP_LOGE(TAG, "TPS65185 no ACK at 0x%02X", MOS_TPS_ADDR);
        return false;
    }
    uint8_t revid = 0;
    if (tps_read(TPS_REG_REVID, &revid) != ESP_OK) {
        ESP_LOGE(TAG, "TPS REVID read failed");
        return false;
    }
    ESP_LOGD(TAG, "TPS65185 REVID=0x%02X", revid);
    if (tps_write(TPS_REG_UPSEQ0, 0xE4) != ESP_OK || tps_write(TPS_REG_UPSEQ1, 0x55) != ESP_OK) {
        ESP_LOGE(TAG, "TPS power-up sequence write failed (REVID=0x%02X)", revid);
        return false;
    }

    /* 2) PWRUP rising edge starts the rails. WAKEUP must stay HIGH: including
     * it in the mask with value 0 (as the first version did) drops the TPS back
     * into SLEEP the instant PWRUP rises -- rails good, I2C dead, PG high. */
    if (set_ctrl_with_tps(state, mask, TPS_BIT_PWRUP | TPS_BIT_VCOM, TPS_BIT_PWRUP | TPS_BIT_VCOM) != ESP_OK) {
        ESP_LOGE(TAG, "TPS PWRUP failed");
        return false;
    }
    if (!tps_wait_pg(true, 250)) {
        uint8_t ports[2] = {0, 0};
        uint8_t pg = 0;
        mos_ioexp_read_inputs(ports);
        tps_read(TPS_REG_PG, &pg);
        ESP_LOGE(TAG, "TPS power-on timeout P0=0x%02X PG=0x%02X (REVID=0x%02X)", ports[0], pg, revid);
        return false;
    }

    /* PWR_GOOD rises a little before the UPSEQ delays expire, and the TPS
     * stretches SCL while it finishes; give it a quiet window before writing. */
    vTaskDelay(pdMS_TO_TICKS(5));

    /* 3) Rails good -> enable outputs and set VCOM. A busy TPS may NACK and
     * expect a retry, so try a few times before giving up. */
    esp_err_t enable_err = ESP_FAIL;
    for (int i = 0; i < 3; ++i) {
        if (i > 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        enable_err = tps_write(TPS_REG_ENABLE, 0x3F);
        if (enable_err == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "TPS ENABLE write try %d: %s", i + 1, esp_err_to_name(enable_err));
    }
    if (enable_err != ESP_OK) {
        uint8_t en = 0;
        uint8_t pg = 0;
        uint8_t int1 = 0;
        uint8_t int2 = 0;
        const esp_err_t r0 = tps_read(TPS_REG_ENABLE, &en);
        const esp_err_t r1 = tps_read(TPS_REG_PG, &pg);
        const esp_err_t r2 = tps_read(TPS_REG_INT1, &int1);
        const esp_err_t r3 = tps_read(TPS_REG_INT2, &int2);
        ESP_LOGE(TAG,
                 "TPS ENABLE write failed (%s/%s) ENABLE=0x%02X PG=0x%02X INT1=0x%02X INT2=0x%02X",
                 esp_err_to_name(enable_err), esp_err_to_name(r1), en, pg, int1, int2);
        ESP_LOGE(TAG, "TPS diag read errors: en=%s pg=%s int1=%s int2=%s",
                 esp_err_to_name(r0), esp_err_to_name(r1), esp_err_to_name(r2), esp_err_to_name(r3));
        uint8_t io[2] = {0, 0};
        if (mos_ioexp_read_inputs(io) == ESP_OK) {
            ESP_LOGE(TAG, "expander P0=0x%02X (PWR_GOOD=%d)", io[0], (io[0] & TPS_BIT_PWRGOOD) ? 1 : 0);
        }
        return false;
    }
    const unsigned vcom = (unsigned)(s_vcom_mv / 10);
    if (tps_write(TPS_REG_VCOM2, (uint8_t)((vcom & 0x100) >> 8)) != ESP_OK ||
        tps_write(TPS_REG_VCOM1, (uint8_t)(vcom & 0xFF)) != ESP_OK) {
        ESP_LOGE(TAG, "TPS VCOM write failed");
        return false;
    }

    state->ep_sth = true;
    epd_ctrl_state_t sth_mask = {.ep_sth = true};
    board_set_ctrl(state, &sth_mask);

    /* 4) Wait for all rails reported good, then release the panel output. */
    const int64_t deadline = esp_timer_get_time() + 200000;
    for (;;) {
        uint8_t pg = 0;
        if (tps_read(TPS_REG_PG, &pg) == ESP_OK && (pg & 0xFA) == 0xFA) {
            break;
        }
        if (esp_timer_get_time() >= deadline) {
            ESP_LOGE(TAG, "TPS PG register timeout");
            return false;
        }
        vTaskDelay(1);
    }

    state->ep_output_enable = true;
    epd_ctrl_state_t out_mask = {.ep_output_enable = true};
    if (set_ctrl_with_tps(state, &out_mask, 0, 0) != ESP_OK) {
        ESP_LOGE(TAG, "panel output enable failed");
        return false;
    }
    ESP_LOGD(TAG, "TPS power-on ok vcom=%d mV (REVID=0x%02X)", s_vcom_mv, revid);
    return true;
}

static void board_poweron(epd_ctrl_state_t* state) {
    s_tps_ok = false;
    if (!mos_ioexp_ready()) {
        ESP_LOGE(TAG, "poweron skipped: no expander");
        return;
    }

    epd_ctrl_state_t mask = {.ep_output_enable = true, .ep_mode = true, .ep_stv = true};
    state->ep_output_enable = false;
    state->ep_stv = true;
    state->ep_mode = false;

    /* First power-on after boot: the TPS may still be ACTIVE from the previous
     * firmware or an interrupted refresh. Take it through a full SLEEP cycle
     * (datasheet 8.4: >=100 ms) instead of waking it a few ms after yanking
     * the rails down -- the vendor never powers on this early, so it never
     * hits that state. */
    if (!s_first_poweron_done) {
        s_first_poweron_done = true;
        uint8_t ports[2] = {0, 0};
        if (mos_ioexp_read_inputs(ports) == ESP_OK && (ports[0] & TPS_BIT_PWRGOOD) != 0) {
            ESP_LOGI(TAG, "TPS rails were up at boot; full sleep cycle first");
            if (!tps_force_sleep()) {
                return;
            }
        }
    }

    /* A failed attempt can leave the TPS half-sequenced; the vendor retries the
     * complete power cycle up to three times, and so do we. */
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt > 0) {
            ESP_LOGW(TAG, "TPS power-on retry %d/2", attempt);
            if (!tps_force_sleep()) {
                return;
            }
        }
        if (tps_poweron_once(state, &mask)) {
            s_tps_ok = true;
            return;
        }
        set_ctrl_with_tps(state, &mask, TPS_BITS_OUT, 0);
    }
    ESP_LOGE(TAG, "TPS power-on failed after 3 attempts");
}

static void board_poweroff(epd_ctrl_state_t* state) {
    s_tps_ok = false;
    epd_ctrl_state_t mask = {.ep_stv = true, .ep_output_enable = true, .ep_mode = true};
    state->ep_stv = false;
    state->ep_output_enable = false;
    state->ep_mode = false;
    board_set_ctrl(state, &mask);
    /* E0470A14-AF 6.1: XOE low at least 12 us before VPOS/VNEG off. */
    esp_rom_delay_us(12);
    if (!mos_ioexp_ready()) {
        return;
    }
    set_ctrl_with_tps(state, &mask, TPS_BIT_VCOM | TPS_BIT_PWRUP, 0);
    vTaskDelay(1);
    set_ctrl_with_tps(state, &mask, TPS_BIT_WAKEUP, 0);
}

static void board_measure_vcom(epd_ctrl_state_t* state) {
    (void)state;
    ESP_LOGW(TAG, "VCOM kick-back measurement not implemented");
}

static void board_set_vcom(int value) {
    s_vcom_mv = value;
}

static float board_temperature(void) {
    return 25.0f;
}

static const EpdBoardDefinition s_board = {
    .init = board_init,
    .deinit = board_deinit,
    .set_ctrl = board_set_ctrl,
    .poweron = board_poweron,
    .measure_vcom = board_measure_vcom,
    .poweroff = board_poweroff,
    .set_vcom = board_set_vcom,
    .get_temperature = board_temperature,
    .gpio_set_direction = NULL,
    .gpio_read = NULL,
    .gpio_write = NULL,
};

/* --------------------------------------------------------------------- */
/* Framebuffer conversion and refresh                                     */
/* --------------------------------------------------------------------- */

void mos_epd_dirty_rows(int32_t y0, int32_t y1) {
    if (y0 > y1) return;
    taskENTER_CRITICAL(&s_dirty_mux);
    if (s_dirty_y0 < 0 || y0 < s_dirty_y0) s_dirty_y0 = y0;
    if (y1 > s_dirty_y1) s_dirty_y1 = y1;
    taskEXIT_CRITICAL(&s_dirty_mux);
}

/* Returns the number of UI rows converted. */
static int32_t convert_ui_to_native(const uint8_t* src, int32_t width, int32_t height, int32_t stride, uint8_t* dst) {
    const int nw = epd_width();
    const int nh = epd_height();
    if (nw != MOS_PANEL_NATIVE_W || nh != MOS_PANEL_NATIVE_H) {
        ESP_LOGW(TAG, "unexpected native geometry %dx%d", nw, nh);
    }
    taskENTER_CRITICAL(&s_dirty_mux);
    const int32_t y0 = s_dirty_y0;
    const int32_t y1 = s_dirty_y1;
    s_dirty_y0 = s_dirty_y1 = -1;
    taskEXIT_CRITICAL(&s_dirty_mux);
    if (s_native_valid && y0 >= 0) {
        mos_fb_convert_i1_rows(dst, nw, nh, src, width, height, stride, y0, y1);
        return y1 - y0 + 1;
    }
    mos_fb_convert_i1(dst, nw, nh, src, width, height, stride);
    s_native_valid = true;
    return height;
}

static enum EpdDrawError refresh(mos_hal_refresh_t mode, int temperature) {
    /* The 470's balanced profile shares MY_WAVEFORM's 20-phase DU table.
     * Reserve the 14-phase table for fast interaction and streaming frames. */
    const EpdWaveform* fast_du = mode == MOS_HAL_REFRESH_FAST ? my_waveform_fast_du() : NULL;
    epd_hl_waveform(&s_hl, fast_du ? fast_du : &MY_WAVEFORM);
    switch (mode) {
        case MOS_HAL_REFRESH_FULL:
            return epd_hl_update_screen_full(&s_hl, MODE_GC16, temperature);
        case MOS_HAL_REFRESH_PARTIAL:
        case MOS_HAL_REFRESH_FAST:
            /* The vendor's ordinary partial path equalizes black over the whole
             * page so diff line/column filtering cannot skip black compensation. */
            return epd_hl_update_screen(&s_hl, MODE_DU | MODE_EQUALIZE_BLACK, temperature);
        case MOS_HAL_REFRESH_CLEAN: {
            enum EpdDrawError err = epd_clear_checked();
            if (err == EPD_DRAW_SUCCESS) {
                err = epd_hl_update_screen_from_white(&s_hl, MODE_GC16, temperature);
            }
            return err;
        }
        default:
            return EPD_DRAW_INVALID_PACKING_MODE;
    }
}

mos_hal_fb_t* mos_epd_framebuffer(void) {
    return s_panel_ready ? &s_fb : NULL;
}

bool mos_epd_ready(void) {
    return s_panel_ready;
}

bool mos_epd_busy(void) {
    return s_flushing;
}

int mos_epd_flush(mos_hal_refresh_t mode) {
    if (!s_panel_ready || s_fb.bits == NULL) {
        return -1;
    }
    if (s_flush_mu == NULL) {
        s_flush_mu = xSemaphoreCreateMutexStatic(&s_flush_mu_storage);
        if (s_flush_mu == NULL) {
            ESP_LOGE(TAG, "flush mutex allocation failed");
            return -1;
        }
    }
    if (xSemaphoreTake(s_flush_mu, portMAX_DELAY) != pdTRUE) {
        return -1;
    }

    s_flushing = true;
    int rc = 0;
#if defined(CONFIG_PM_ENABLE)
    flush_pm_hold(true);
#endif

    const int64_t t0 = esp_timer_get_time();
    uint8_t* native = epd_hl_get_framebuffer(&s_hl);
    const int32_t converted_rows = convert_ui_to_native(s_fb.bits, s_fb.width, s_fb.height, s_fb.stride, native);

    const int temperature = (int)(epd_ambient_temperature() + 0.5f);
    const int64_t t1 = esp_timer_get_time();

#if MOS_EPD_IRQ_DIAG_ENABLED
    mos_hal_irq_diag_flush_pre();
#endif
    epd_poweron();
    const int64_t t2 = esp_timer_get_time();
    int64_t t3 = t2;
    int irq_masked = 0;
    (void)irq_masked;
    if (!s_tps_ok) {
        ESP_LOGE(TAG, "flush aborted: panel power not ready");
        rc = -2;
    } else {
#if MOS_EPD_IRQ_DIAG_ENABLED
        mos_hal_irq_diag_flush_begin();
#endif
#if MOS_EPD_IRQ_CONTAIN_ENABLED
        irq_masked = mos_hal_irq_contain_begin();
#endif
        const enum EpdDrawError err = refresh(mode, temperature);
#if MOS_EPD_IRQ_CONTAIN_ENABLED
        mos_hal_irq_contain_end();
#endif
#if MOS_EPD_IRQ_DIAG_ENABLED
        mos_hal_irq_diag_flush_stop();
#endif
        t3 = esp_timer_get_time();
        if (err != EPD_DRAW_SUCCESS) {
            ESP_LOGE(TAG, "refresh mode %d failed: 0x%X", (int)mode, (unsigned)err);
            rc = -3;
        }
    }
    epd_poweroff();
    const int64_t t4 = esp_timer_get_time();
#if MOS_EPD_IRQ_DIAG_ENABLED
    mos_hal_irq_diag_flush_end((int)mode, rc, irq_masked);
#endif
    if (rc == 0) {
        /* "draw" is the waveform itself; the rest is overhead around it. */
        ESP_LOGI(TAG, "flush mode=%d %lld ms (convert %lld/%ld rows, power-on %lld, draw %lld, power-off %lld)",
                 (int)mode, (long long)((t4 - t0) / 1000), (long long)((t1 - t0) / 1000), (long)converted_rows,
                 (long long)((t2 - t1) / 1000), (long long)((t3 - t2) / 1000), (long long)((t4 - t3) / 1000));
    }

#if defined(CONFIG_PM_ENABLE)
    flush_pm_hold(false);
#endif
    s_flushing = false;
    xSemaphoreGive(s_flush_mu);
    return rc;
}

/* --------------------------------------------------------------------- */
/* Init + optional self test                                             */
/* --------------------------------------------------------------------- */

#if MOS_HAL_SELFTEST_ENABLED
static void fb_set_black(int32_t x, int32_t y) {
    if (x < 0 || x >= s_fb.width || y < 0 || y >= s_fb.height) {
        return;
    }
    s_fb.bits[(size_t)y * (size_t)s_fb.stride + (size_t)(x >> 3)] &= (uint8_t)~(0x80u >> (x & 7));
}

static void fb_fill_black_rect(int32_t x, int32_t y, int32_t w, int32_t h) {
    for (int32_t yy = y; yy < y + h; ++yy) {
        for (int32_t xx = x; xx < x + w; ++xx) {
            fb_set_black(xx, yy);
        }
    }
}

static void draw_selftest_pattern(void) {
    memset(s_fb.bits, 0xFF, (size_t)s_fb.stride * (size_t)s_fb.height);
    const int32_t w = s_fb.width;
    const int32_t h = s_fb.height;
    const int32_t b = 3;
    fb_fill_black_rect(0, 0, w, b);
    fb_fill_black_rect(0, h - b, w, b);
    fb_fill_black_rect(0, 0, b, h);
    fb_fill_black_rect(w - b, 0, b, h);

    const int32_t cell = 32;
    for (int32_t y = 64; y + cell <= h - 64; y += cell) {
        for (int32_t x = 64; x + cell <= w - 64; x += cell) {
            if (((x / cell) + (y / cell)) & 1) {
                fb_fill_black_rect(x, y, cell, cell);
            }
        }
    }
    ESP_LOGI(TAG, "self test pattern drawn, flushing FULL");
}
#endif

int mos_epd_init(void) {
    if (s_panel_ready) {
        return 0;
    }

    /* Quiet the vendor renderer per-flush INFO traces (same choice the vendor
     * firmware makes); errors and warnings still come through. */
    esp_log_level_set("epdiy", ESP_LOG_WARN);
    esp_log_level_set("epd_path", ESP_LOG_WARN);
    esp_log_level_set("epd_lcd", ESP_LOG_WARN);
    esp_log_level_set("epd_eink4p", ESP_LOG_WARN);
    esp_log_level_set("epd", ESP_LOG_WARN);

    if (!s_flush_mu) s_flush_mu = xSemaphoreCreateMutexStatic(&s_flush_mu_storage);
    epd_init(&s_board, &E0470A14_AF, EPD_LUT_1K);
    epd_set_vcom((uint16_t)MOS_TPS_VCOM_MV);
    /* Landscape native buffer; the UI mapping lives in convert_ui_to_native(). */
    epd_set_rotation(EPD_ROT_LANDSCAPE);
    my_waveform_init();
    s_hl = epd_hl_init(&MY_WAVEFORM);

    const size_t fb_bytes = (size_t)s_fb.stride * (size_t)s_fb.height;
    s_fb.bits = (uint8_t*)heap_caps_malloc(fb_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_fb.bits == NULL) {
        s_fb.bits = (uint8_t*)heap_caps_malloc(fb_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_fb.bits == NULL) {
        ESP_LOGE(TAG, "no framebuffer memory (%u bytes)", (unsigned)fb_bytes);
        return -2;
    }
    memset(s_fb.bits, 0xFF, fb_bytes); /* white */

    /* The panel is powered lazily: every flush does poweron/poweroff (see
     * mos_epd_flush), exactly like the vendor firmware. Probing the rails here
     * used to add an extra power cycle in the first second after boot, which
     * the TPS does not like when it was left active by a previous boot. */
    s_panel_ready = true;

    ESP_LOGI(TAG, "panel ready native=%dx%d ui=%dx%d stride=%d fb=%u B (power tested on first flush)",
             epd_width(), epd_height(), (int)s_fb.width, (int)s_fb.height, (int)s_fb.stride, (unsigned)fb_bytes);
#if MOS_EPD_IRQ_DIAG_ENABLED
    /* Reference layout before the network service initializes Wi-Fi. */
    mos_hal_irq_diag_dump("epd init, before wifi");
#endif

#if MOS_HAL_SELFTEST_ENABLED
    draw_selftest_pattern();
    const int rc = mos_epd_flush(MOS_HAL_REFRESH_FULL);
    ESP_LOGI(TAG, "self test flush rc=%d", rc);
#endif
    return 0;
}

bool mos_epd_camera_lock(int timeout_ms) {
    return s_panel_ready && s_flush_mu &&
        xSemaphoreTake(s_flush_mu, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}
void mos_epd_camera_unlock(void) { xSemaphoreGive(s_flush_mu); }

bool mos_hal_panel_io_lock(uint32_t timeout_ms) {
    return s_panel_ready && s_flush_mu &&
        xSemaphoreTake(s_flush_mu, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}
void mos_hal_panel_io_unlock(void) { xSemaphoreGive(s_flush_mu); }
