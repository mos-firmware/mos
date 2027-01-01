# Metalio E-INK 4 Plus — emulator board model (data only)

`metalio-e-ink4-plus.json` describes the board to `esp-emu --cosim-board`.
It is a **register-file model**: every I2C device acknowledges and reads back
what the firmware writes, so `esp-emu` gets past init, and nothing more. No
behaviour is modelled (no touch coordinates, no ticking RTC, no PMIC
sequencing) — see `docs/EMULATOR.md` for what that costs and what a `.wasm`
part would add.

The board file format is **strict JSON** (serde, `deny_unknown_fields`), so it
cannot carry comments and cannot carry extra keys: `//` fails with
`key must be a string`, and a `_comment` key fails with `unknown field`. The
commentary lives here.

Everything sits on **I2C port 1, SDA=GPIO0, SCL=GPIO1** (`mos_board.h`:
`MOS_I2C_SDA`/`MOS_I2C_SCL`/`MOS_I2C_PORT`). `sd.img` is the SD card in the
SDMMC slot (4-bit, CLK=24 CMD=25 D0=20), created by `tools/emu/mkfat16.py`
if it is missing.

## Register values that matter

### `ioexp` — PCA9555/TCA9555 at 0x20, `fill: 0xFF`

`mos_hal_ioexp.c` probes 0x20..0x27 and takes the first ACK. Two input bits
decide whether the panel comes up at all:

| bit | signal | what 0xFF gives |
|---|---|---|
| P0.7 | `PWR_GOOD` from the TPS65185 (input) | high = "power good" |
| P1.7 | power key (input, low active) | high = released |

`mos_hal_epd.c` waits for `ports[0] & (1 << MOS_IO_PWR_GOOD)` before it
enables the rails, so **`fill: 0xFF` is load-bearing**: with 0x00 the boot
stops at "panel power not ready". The output pins (P0.0 VCOM_CTRL, P0.1
PWRUP, P0.2 WAKEUP, …) are written by the firmware and read back from the
regfile, which is enough.

### `tps` — TPS65185 at 0x68, `fill: 0xFF`

`mos_hal_epd.c` uses 8-bit registers: `ENABLE` 0x01 ← 0x3F, `UPSEQ0` 0x09 ←
0xE4, `UPSEQ1` 0x0A ← 0x55, `VCOM1/2` 0x03/0x04 ← VCOM (1200 mV), `REVID` 0x10
read, `PG` 0x0F read and checked as `(pg & 0xFA) == 0xFA`. `fill: 0xFF`
therefore reports power good; with `fill: 0x00` the firmware logs a PG
warning (it does not abort).

### `touch` — FT6336U at 0x38, 8-bit registers

`mos_hal_touch.c` reads the chip ID at 0xA3 and the firmware version at 0xA6:

* `0xA3 = 0x64` — `FT_CHIP_ID_6336`; makes the boot log say
  `FT6336U chip=0x64 (FT6336)` instead of `chip=0xFF`.
* `0xA6 = 0x01` — arbitrary non-zero firmware version, only logged.

Touch points are **not** modelled: register 0x02 (`TD_STATUS`) reads 0xFF, so
the driver sees 15 fingers and no valid event. Real touches need a part.

### `rtc` — PCF8563 at 0x51, `fill: 0x00`

BCD time, frozen at 2026-12-14 12:30:00 (`0x02` seconds/VL, `0x03` minutes,
`0x04` hours, `0x05` day, `0x06` weekday, `0x07` month, `0x08` year). `0x02 =
0x00` clears the VL (voltage-low) flag, so `mos_svc` treats the calendar as
valid instead of logging `VL set (oscillator stopped)`. Nothing ticks; the
clock is whatever this file says.

### `gauge` — BQ27220 at 0x55, `fill: 0x00`

`mos_hal_power.c` reads 16-bit little-endian words at 8-bit command codes:

* `0x08/0x09 = 0x3C, 0x0F` → 0x0F3C = **3900 mV** (`buf[0] | buf[1] << 8`),
  which passes the 2500–5000 mV sanity check and lands mid-curve.
* `0x0C/0x0D = 0x00, 0x00` → 0 mA, so the status bar does not claim charging.

With `fill: 0x00` an unlisted register reads 0, which is a plausible gauge
answer; voltage 0 would be rejected by the sanity check and the battery would
read `-1%` as before.

### `charger` — CX25601N at 0x6B, `fill: 0xFF`

Only ACKed during init. The charging flag does **not** come from here, it comes
from the gauge's current register above. `0x1E = 0x00` means no USB power, so
auto power-off runs.

### `sd` — SD card

`image: "sd.img"` is resolved relative to this file (the emulator refuses
paths outside the board file's directory). `run.sh` creates it with
`mkfat16.py`, which pre-creates `metalio/e-ink/{apps,shared,user}`.

Those directories have to be on the card: `mos_mkdir_p()` walks from the first
path component, which is the mount point itself, and `mkdir("/sdcard")` fails
inside FatFS with `EINVAL`, so it returns before creating anything. That is why
a blank card logs `create_failed` *and* `registry … result=missing`, while this
image logs `create_failed` (the same mount-point mkdir) but
`registry stage=done apps=0`. The `registry` line is the one that tells you the
tree is usable.

## Guesses

* FT6336U firmware version `0x01` — any value works, it is only logged.
* PCF8563 time — synthetic, frozen; only used to make the calendar "valid".
* CX25601N register map — not modelled at all, `fill: 0xFF` is arbitrary.
* BQ27220 3900 mV — chosen to look like a half-full pack; the discharge curve
  is the vendor's (`voltage_to_percent`).
* Whether the real board's expander drive strength / TPS timing tolerates the
  instant ACKs of a regfile: the emulator answers in zero time, the firmware's
  own delays (`MOS_TPS_WAKEUP_DELAY_US`, `MOS_TPS_RAIL_SETTLE_MS`) still run.
