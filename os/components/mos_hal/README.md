# mos_hal — board layer (W1)

Implements `os/interfaces/mos_hal.h` for the Metalio E-Ink 4 Plus (470,
ESP32-S31). No LVGL, no vendor UI code. Pins and board constants live in
`include/mos_board.h` (extracted from the vendor `config.h`, schematic V1.5).

## Display

- Panel: ED047TC2 / E0470A14-AF, 1216×684 native, 8-bit parallel, EPDiy LCD
  renderer, TPS65185 power sequencer behind a PCA9555 latch.
- Driver: the vendor EPDiy tree in `main/boards/common/display/epdiy/` is
  compiled in place by `CMakeLists.txt` (no copy in this component). The board
  definition (bus pins, TPS power-on/off, VCOM) is in `mos_hal_epd.c`; it
  mirrors the vendor adapter's sequence but owns its own I2C/PCA9555 code.
- Waveform: vendored `MY_WAVEFORM` (DU, GC16, GL16) plus the trimmed fast set,
  same as the vendor firmware.

### Framebuffer

`mos_hal_framebuffer()` returns a static `mos_hal_fb_t`:

| field | value |
|---|---|
| width | 684 (UI portrait) |
| height | 1216 |
| stride | **88** |
| format | `MOS_HAL_FMT_I1`, MSB first, 0 = black, 1 = white |

684 is **not** byte aligned (85.5 bytes); the stride is rounded up to 88
(4-byte rows). Consumers must use `fb->stride`, not `width / 8`. Bits beyond
`width` in the last byte of a row are ignored by the HAL.

Flush converts the portrait 1-bit buffer into the EPDiy native 4-bpp landscape
buffer with `native_x = y`, `native_y = 683 - x` (the vendor UI mapping; touch
coordinates are the inverse, so a touch maps to the same pixel).

### Refresh modes

| mode | implementation | status |
|---|---|---|
| `MOS_HAL_REFRESH_FULL` | `epd_hl_update_screen_full(MODE_GC16)` | vendor-equivalent, exercised by the self test |
| `MOS_HAL_REFRESH_PARTIAL` | `epd_hl_update_screen(MODE_GL16 \| MODE_EQUALIZE_BLACK)` | vendor ordinary partial path, **needs device test** |
| `MOS_HAL_REFRESH_FAST` | `epd_hl_update_screen(MODE_DU \| MODE_EQUALIZE_BLACK)` | vendor ordinary partial path, **needs device test** |
| `MOS_HAL_REFRESH_CLEAN` | `epd_clear_checked()` then GC16 from white | vendor clear path, **needs device test** |

`mos_hal_flush()` blocks until the frame is done (EPDiy's renderer is
synchronous). Concurrent calls are serialized with a mutex.

### M1 self test

```
idf.py -B build/w1 -DMOS_HAL_SELFTEST=1 -DIDF_TARGET=esp32s31 build
```

Draws a 3 px border and a 32 px checkerboard and flushes `FULL` once from init.
Default off.

## Touch

FT6336U at 0x38 on the shared I2C bus, INT on GPIO5 (unused: polling). One
6-byte read per `mos_hal_touch_poll()`; edges are derived here. Coordinates are
reported in the same 684×1216 portrait frame as the framebuffer. Presses on the
cover-glass virtual keys (y ≈ 1600) are turned into key events (prev → BACK,
home → HOME, next → DOWN) instead of touch points.

Known limit: a tap shorter than the caller's poll interval can be missed; the
chip holds contact while the finger is down.

## Keys

All low active. The two physical side keys are the top **AI key** (GPIO61, the
vendor's assistant key and the BOOT strap) and the lower expander **P17**.
Mos maps the top AI key → POWER (screen sleep/wake) and P17 → HOME; P10 →
VOLUME_UP, P11 → VOLUME_DOWN. Keep all three expander keys configured as inputs.
The shell input task polls them during panel refresh with 30 ms debounce.
The cover-glass next key keeps the distinct DOWN navigation event.

## SD

SDMMC slot 0, 4-bit, mounted at `/sdcard` by `mos_hal_sd_mount()` (idempotent;
also attempted from init). S31 needs an internal DMA bounce buffer
(4 KiB, 64 B aligned) and `check_buffer_alignment`; both are installed. No
100 kHz probing retry (vendor has one) — a card that fails enumeration shows a
mount error.

## Power / light

- BQ27220 gauge at 0x55: voltage 0x08 / current 0x0C, cached 1 s. Percent uses
  the vendor discharge curve; `mos_hal_battery_percent()` returns -1 when the
  gauge has never answered.
- Charging = current > +5 mA (same rule as the vendor gauge wrapper).
- `mos_hal_keep_awake()` uses an `ESP_PM_CPU_FREQ_MAX` lock; it is a no-op
  unless the project enables `CONFIG_PM_ENABLE`.
- `mos_hal_poweroff()` repeats the vendor P13 shutdown pulses until the power is gone, never deep sleep:
  that leaves the peripheral rails on. After 10 s without effect on battery it disconnects the cell.
- CX25601N at 0x6B gets the vendor's charge settings at boot. `mos_hal_battery_cutoff()` sets its
  register 0x18 to 1, which disconnects the cell until USB power returns.
- A HAL task cuts the battery at 3.0 V even if the UI hangs; the shell shuts down cleanly before that.
- Frontlight: cool GPIO6 / warm GPIO7, LEDC 20 kHz, 10-bit, 10 % max duty
  (vendor board limit); `warmth` 0 = cool only, 100 = warm only.

## Not in this round

RTC (PCF8563), accelerometer, vibration motor, audio, USB MSC, VCOM
calibration/kickback measurement, L8 (8-bit) framebuffer path.

## Light sleep

`mos_hal_light_sleep(ms)` stops both cores until a side key or the timer. It takes the panel, SD volume and
I2C locks first, keeps the peripheral power domains and P05/P14 on, and uses the vendor's `s31_sleep` module
for ESP-IDF 6.1's missing PSRAM clock fixes. If the chip does not wake, the RTC watchdog resets it and light
sleep stays off until the next start.

- `-DMOS_LIGHT_SLEEP=OFF`: needed in the emulator, which stops at ESP32-S31 light sleep.
- `-DMOS_POWER_LOG=ON`: test builds append time asleep, current and mAh to `/sdcard/mos-power.txt`.
