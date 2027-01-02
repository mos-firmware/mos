/* Internal contracts between mos_hal translation units. Not part of the public
 * board contract (os/interfaces/mos_hal.h). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <driver/i2c_master.h>
#include <esp_err.h>

#include "mos_hal.h"

/* ---- shared I2C bus (GPIO0/1) ------------------------------------------ */

esp_err_t mos_bus_init(void);
bool mos_bus_ready(void);

/* Take/release the bus for a sequence of helpers below. Helpers that take an
 * address internally lock for the duration of one transfer. */
bool mos_bus_lock(int timeout_ms);
void mos_bus_unlock(void);

esp_err_t mos_bus_probe(uint8_t addr7, int timeout_ms);
esp_err_t mos_bus_write_reg(uint8_t addr7, uint8_t reg, const uint8_t* data, size_t len);
esp_err_t mos_bus_read_reg(uint8_t addr7, uint8_t reg, uint8_t* data, size_t len);
/* Same two operations with an explicit transaction timeout. The TPS65185
 * clock-stretches through its power-up sequence; with the default 100 ms the
 * ENABLE write times out even though the device would ACK (the vendor uses
 * 1000 ms for every TPS register access). */
esp_err_t mos_bus_write_reg_to(uint8_t addr7, uint8_t reg, const uint8_t* data, size_t len, int timeout_ms);
/* Register read with a STOP between the register byte and the data phase.
 * The TPS65185 does not decode a repeated start for reads: it answers with
 * garbage (the same byte for every register) and its next write can NACK.
 * The vendor driver reads it this way, so keep the same wire format. */
esp_err_t mos_bus_read_reg_stop(uint8_t addr7, uint8_t reg, uint8_t* data, size_t len);
/* STOP-separated read with an explicit transaction timeout. */
esp_err_t mos_bus_read_reg_stop_to(uint8_t addr7, uint8_t reg, uint8_t* data, size_t len, int timeout_ms);
/* ---- PCA9555 IO expander (TPS control, keys, rails) -------------------- */

esp_err_t mos_ioexp_init(void);
bool mos_ioexp_ready(void);
uint8_t mos_ioexp_addr(void);
esp_err_t mos_ioexp_set_output(int pin, bool high);
esp_err_t mos_ioexp_update(int port, uint8_t mask, uint8_t value);
esp_err_t mos_ioexp_read_inputs(uint8_t out[2]);
uint8_t mos_ioexp_output_latch(int port);

/* ---- parallel panel (EPDiy + TPS65185) --------------------------------- */

int mos_epd_init(void);
bool mos_epd_ready(void);
mos_hal_fb_t* mos_epd_framebuffer(void);
int mos_epd_flush(mos_hal_refresh_t mode);
bool mos_epd_busy(void);
void mos_epd_dirty_rows(int32_t y0, int32_t y1);

/* ---- Wi-Fi vs EPD interrupt experiments (mos_hal_irqdiag.c) ------------- */
/* Built only with -DMOS_EPD_IRQ_DIAG=ON / -DMOS_EPD_IRQ_CONTAIN=ON; see
 * docs/WIFI-DISPLAY-MEMORY.md. */
#if defined(MOS_EPD_IRQ_DIAG) && MOS_EPD_IRQ_DIAG
void mos_hal_irq_diag_dump(const char* when);
void mos_hal_irq_diag_flush_pre(void);
void mos_hal_irq_diag_flush_begin(void);
void mos_hal_irq_diag_flush_stop(void);
void mos_hal_irq_diag_flush_end(int mode, int rc, int masked);
#endif
#if defined(MOS_EPD_IRQ_CONTAIN) && MOS_EPD_IRQ_CONTAIN
int mos_hal_irq_contain_begin(void);
void mos_hal_irq_contain_end(void);
#endif

/* ---- input ------------------------------------------------------------- */

int mos_touch_init(void);
bool mos_touch_poll(mos_hal_touch_t* out);

int mos_keys_init(void);
bool mos_key_poll(mos_hal_key_t* out);
uint32_t mos_key_power_held_ms(void);
/* Used by the touch layer for cover-glass virtual keys. */
void mos_keys_push(mos_hal_key_id_t id, bool pressed);

/* ---- storage ----------------------------------------------------------- */

int mos_sd_mount(void);
bool mos_sd_ready(void);
/* Keep every file operation out while the chip sleeps. True without a card. */
bool mos_sd_lock(void);
void mos_sd_unlock(void);

/* ---- light sleep (mos_hal_sleep.cpp) ------------------------------------ */

void mos_sleep_init(void);

/* ---- power / frontlight ------------------------------------------------ */

int mos_power_init(void);
int mos_power_battery_percent(void);
bool mos_power_charging(void);
void mos_power_keep_awake(bool on);
bool mos_power_awake_requested(void);
bool mos_power_external(void);
int mos_power_battery_ma(void);
void mos_power_off(void);
int mos_power_battery_mv(void);
void mos_power_battery_cutoff(void);

int mos_frontlight_init(void);
int mos_frontlight_set(int percent, int warmth);

/* Serialize camera controller lifetime with panel DMA. */
bool mos_epd_camera_lock(int timeout_ms);
void mos_epd_camera_unlock(void);
