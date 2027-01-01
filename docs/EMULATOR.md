# Running mOS in the ESP32-S31 emulator

Espressif's `esp-emu` runs the real mask ROM, the real second-stage bootloader
and the real firmware image on a model of the chip. For mOS that means the core
boots to the shell without a board on the desk: PSRAM comes up, EPDiy drives the
LCD peripheral, the I2C devices answer, the SD card mounts and Wi-Fi associates.
This document says what that is good for, what it cannot do, and how the
harness in `tools/emu/` uses it.

Verified with **esp-emu 1.5.0**, repo `espressif/esp-emulator` at
`d145c96` (2026-12-12), IDF **v6.1**, core app `6ef40d7`, on Linux.

## Quick start

```sh
tools/emu/run.sh                                    # boot, wait for "shell ready"
tools/emu/run.sh --screenshot /tmp/home.png         # + PNG of the panel frame
tools/emu/run.sh --build-dir w29emu --rebuild       # build, then boot that dir
tools/emu/run.sh --merge-only                       # only the merged image
```

Exit status is 0 only if the marker appears (default `shell ready`) and the
requested screenshot exists, so the same command is the CI smoke. Logs go to
`tools/emu/build/run-<stamp>.log` (firmware console) and `.log.emu`.

Booting to the shell takes about 1.2 s of emulated time; a run with
`--expect "shell ready"` finishes in a few seconds. Emulation runs at roughly
0.85–1× real time — this is a board in a box, not a fast simulator.

## What runs

| | status |
|---|---|
| Mask ROM → bootloader → `app_main` | works (ROM embedded in esp-emu) |
| 16 MB flash, DIO 80 MHz, 16 MB octal PSRAM @200 MHz | works (`--psram-size 16M`) |
| LCD (i80) peripheral + EPDiy scan-out | works; an i80 refresh takes the time the pixel clock says (~620 ms) |
| LVGL → `mos_fb_convert_i1` → EPDiy canvas | works; the canvas can be dumped (screenshots below) |
| I2C master on GPIO0/1 | works; devices are register files (`--cosim-board`) |
| SDMMC 4-bit card | works from a FAT image; mounts, reads, writes |
| Wi-Fi station | works against the emulator's built-in SoftAP (`myssid`) |
| Timers, watchdogs, RMT, LEDC, I2S, ADC, JPEG/PPA, DMA | emulated on S31 per the vendor matrix |
| `--control-tcp` (`reset`, `sd eject/insert`, flash R/W) | works; one process survives resets |
| GDB stub, breakpoints, memory dumps, `--trace` | works with the app ELF |
| Panic/abort interception with backtraces | works (`--elf`), good for CI failures |

Boot log with the board model (abridged):

```
I (445) mOS: mOS core boot
I (445) mos_hal.ioexp: ready at 0x20 P0=0xFF P1=0xFF
I (525) mos_hal.epd: init 1216x684 bus=8 pclk=20MHz tps=i2cok
I (535) mos_hal.epd: TPS power-on ok vcom=1200 mV
I (545) mos_hal.epd: panel ready native=1216x684 ui=684x1216 stride=88 fb=107008 B
I (855) mos_hal.touch: FT6336U chip=0x64 (FT6336) fw=0x01 addr=0x38
I (875) mos_hal.sd: mounted at /sdcard
I (895) mos_hal: board ready sd=ok battery=77%
I (945) mOS.net: wifi: station ready
I (945) mos_svc: services ready nvs=1 rtc=1 language=en-US tz=0min
I (1205) mos_shell: shell ready (684x1216)
I (1805) mos_hal.epd: flush mode=0 620 ms
```

Two lines to know about when reading logs:

* `operation=runtime stage=…_dir result=create_failed` appears on every run,
  with any card. `mos_mkdir_p()` starts at the mount point itself and
  `mkdir("/sdcard")` fails with `EINVAL` inside FatFS, so it returns before
  creating anything. The card has to ship the tree (`mkfat16.py` does).
* `operation=registry stage=done apps=0` is the line that matters: it means the
  app directory was found and scanned. On a blank card the same line says
  `stage=open … result=missing`.

## What does not

* **Light sleep.** The emulator stops when mOS puts the chip to sleep, about 6 minutes after the last input.
  For longer runs, build with `-DMOS_LIGHT_SLEEP=OFF`.
* **Sleep and power management.** Deep sleep, light sleep and the LP core are
  emulated for ESP32, C3 and C6 only; on S31 they are marked "not yet". The
  power-policy work in `main/sysmgmt/power` cannot be tested here at all.
* **The panel itself.** There is no e-ink panel model: no waveform/LUT, no
  TPS rail sequencing beyond what the firmware does over I2C/GPIO, no
  temperature compensation. The LCD peripheral is driven and timed, but the
  pixels never reach a display model.
* **A live display.** `esp-emu` has viewers for SPI panels (`lcd-view`,
  ST7789/ILI9341 command sets) and for P4's MIPI DSI (`dsi-view`). There is
  none for i80/RGB, which is what EPDiy uses. Screenshots work through GDB
  instead (below).
* **Behaviour on I2C.** The board model is six register files. There are no
  touch coordinates, no ticking RTC, no PMIC state machine, no fuel-gauge
  coulomb counting. Anything that needs a device to *react* needs a part.
* **Cellular.** No modem model; UART2 works, so a part or a `--cosim-tcp`
  process could answer AT commands. Today the firmware gives up cleanly and
  logs `hardware absent`.
* **Bluetooth.** Emulated on S31, but only through `--ble-hci tcp:…` (a virtual
  controller such as Bumble) or a Linux adapter, and it needs `--elf`. The
  firmware's BLE host is not wired yet, so there is nothing to test.
* **The emulator core cannot be patched.** The public repository ships the
  installer, docs, the part SDK, examples and test apps — not the emulator
  source. Extension is out-of-process: `.wasm` parts, `--cosim-tcp` models,
  board files, command-line flags.

## The "parts win a port" rule

From the emulator's part documentation:

> On a port that has a part, only parts answer. An address no part claims gets
> a NACK… A port with no part keeps the emulator's own devices.

Every mOS device shares I2C port 1 (expander, TPS, touch, RTC, gauge, charger).
So the moment one `.wasm` part is wired to that bus, the six register files go
silent — verified: adding the upstream `bq27220.wasm` to port 1 makes the
expander NACK and boot stops at `mos_hal.ioexp`. A behavioural board therefore
needs **all six** devices as parts, not one. That is the main cost in the
estimate below, and the reason the MVP stops at register files.

A part is also refused if it drives a pin or answers an address another part
already has, and pins are checked against the S31's pad list — useful for
catching board-file typos before boot.

## The board model

`tools/emu/board/metalio-e-ink4-plus.json` (strict JSON; the commentary is in
`board/README.md` because the parser rejects comments and unknown keys):

| device | type | why |
|---|---|---|
| PCA9555 0x20 | regfile, fill 0xFF | P0.7 `PWR_GOOD` and P1.7 power key must read high or the panel never powers |
| TPS65185 0x68 | regfile, fill 0xFF | `PG` is checked as `(pg & 0xFA) == 0xFA`; 0xFF passes |
| FT6336U 0x38 | regfile + chip ID 0xA3=0x64 | the driver logs the chip ID; touch points are not modelled |
| PCF8563 0x51 | regfile + frozen BCD time | clears the VL flag so the calendar is "valid" |
| BQ27220 0x55 | regfile, voltage 3900 mV | keeps the battery percentage sane instead of `-1%` |
| CX25601N 0x6B | regfile | 0x1E = 0 (no USB power), so auto power-off runs; charging is derived from the gauge current |
| SD card | `sdcard`, `sd.img` | blank FAT16 with `metalio/e-ink/{apps,shared,user}` |

`--i2c-regfiles` is the fallback path: the same devices as `--i2c-dev` flags
(with the same preloads) plus `--sd`, for when the board file is unavailable.
The two are equivalent for boot; the board file is the supported one.

## Screenshots

There is no i80 viewer, so the harness reads the framebuffer over GDB:

1. `esp-emu --gdb 3333 --gdb-halt` holds the chip at reset until a debugger
   attaches, so the first refresh cannot slip past.
2. `screenshot.gdb` sets a breakpoint on `mos_epd_flush`, continues, and dumps
   `s_fb.bits` — the 684×1216 I1 UI canvas, stride 88 — for 107008 bytes.
3. `fb2png.py` expands 1 bpp to RGB (set bit = white) and writes a PNG with
   zlib only.
4. The harness detaches, lets the refresh finish (`--exit-on "flush mode=0"`, so
   the console log is flushed rather than cut by a signal) and reports the PNG.

What you get is exactly what the panel would be sent, not a simulation of the
UI: status bar, home card, text and buttons, including the 1-bit font
rasterisation. Because the board model feeds the I2C devices, the status bar
also shows what those devices say: the clock comes from the frozen PCF8563 time
(12:30) and the battery from the 3900 mV gauge (77%). Limits: it needs the
unstripped ELF, it pauses the board for the duration of the dump, and it
captures one frame (the first refresh after boot). A second screenshot later in
a run would need a second breakpoint or a trigger on a console marker.

## CI

```sh
tools/emu/run.sh --expect "shell ready" --screenshot tools/emu/build/home.png --timeout 45
```

* 0 — marker found and PNG written.
* 1 — either missing; the console and emulator logs are tailed to stderr.
* 2 — environment problem (no esp-emu, no build dir, no esptool/gdb).

The run also fails if the merged image cannot be produced, so a broken build
directory shows up as a harness failure rather than a silent skip.

Runs are not concurrent-safe: they use fixed ports (5556 control, 3333 GDB).
Serialise CI jobs, or pass `--control-port none --gdb-port N` to separate them.

## sim/ vs the emulator

They answer different questions, and both should stay.

| | `sim/` | `esp-emu` |
|---|---|---|
| what runs | LVGL 9.5 on the host, `struct mos_api` over LVGL | the real firmware on a chip model |
| speed | instant, no boot | ~real time, ~1.2 s to the shell |
| covers | layout, fonts, 1-bit rendering, app ABI, input scripts | drivers, init order, heap/PSRAM pressure, partitions/OTA, Wi-Fi, SD/VFS, timing, panics |
| misses | every driver, HAL, storage, radio | nothing UI-specific — but input/PMIC behaviour needs parts |
| use it for | UI iteration, screenshots of layouts, app ABI tests | integration smoke, HAL regressions, "does the board still boot and draw" |

Rule of thumb: if the change is inside `main/ui` or `sdk/`, use `sim/`; if it
touches `os/`, a driver, storage or timing, use the emulator before flashing.

## Effort to a full board

The MVP delivered here (data-only) is **0.5 day** of work: board file, merge +
run + marker + screenshot, SD image, docs. It already gives boot-to-shell, the
EPDiy path, Wi-Fi and SD.

A behavioural board — enough to drive the UI from the emulator — is **1–2 days**
(boot + shell + screenshot + SD + expander keys), and a complete board with
touch, PMIC and RTC behaviour is **3–5 days**:

| work | days | file |
|---|---|---|
| rustup + `wasm32-unknown-unknown`, vendor `esp-part` | 0.3 | — |
| PCA9555 part (latch, PWR_GOOD, power key, RTC INT) | 1.0 | `parts/pca9555/src/lib.rs` |
| FT6336U part (chip ID, touch points, INT line) | 1.0 | `parts/ft6336u/src/lib.rs` |
| TPS65185 part (PWRUP/WAKEUP, PG, VCOM) | 0.5–1.0 | `parts/tps65185/src/lib.rs` |
| PCF8563 RTC + BQ27220 gauge (upstream part to adapt) | 0.5 | `parts/pcf8563/`, `parts/bq27220/` |
| optional cellular modem over UART | 1.0 | `parts/cellular_uart/src/lib.rs` |

Upstream parts are 140–520 lines of Rust each, so these are modelling jobs on
datasheets we already have, not research.

## Environment notes

* These notes assume `esp-emu` in `~/.local/bin`, ESP-IDF v6.1 at `~/esp-idf`, toolchain
  and GDB under `~/.espressif`, esptool 5.7 in the IDF Python env.
* esp-emu merges with `esptool merge-bin @flash_args`, so the image follows the
  build's own offsets and flash size rather than hard-coded numbers.
* Everything is unprivileged: no TAP, no sudo. Networking uses the emulator's
  user-mode backend; the TAP probe fails and it falls back silently.
* `--elf` makes esp-emu print `BLE: no VHCI symbols found`; harmless, it just
  means the firmware does not use Bluetooth yet.
* IDF logs `i2c.common: GPIO 0/1 is not usable, maybe conflict with others` for
  our I2C pins while the bus still comes up. Worth checking against hardware:
  it may be an S31 pad restriction or an emulator pin-map difference.
