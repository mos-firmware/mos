# tools/emu — boot mOS in the ESP32-S31 emulator

Thin harness around Espressif's `esp-emu`: merge the core build into one flash
image, boot it with a data-only board model, check that the shell came up, and
optionally grab a PNG of what the panel would show.

Full background, limits and the sim-vs-emulator split: `docs/EMULATOR.md`.

## Quick start (on Linux)

```sh
# one-off: esp-emu 1.5.0
curl -fsSL https://raw.githubusercontent.com/espressif/esp-emulator/main/install.sh | sh

tools/emu/run.sh                       # boot os/build/int8, wait for "shell ready"
tools/emu/run.sh --screenshot /tmp/home.png
tools/emu/run.sh --build-dir w29emu --rebuild   # fresh build dir, then boot it
tools/emu/run.sh --merge-only          # just produce the merged image
```

Exit code is 0 only when the marker (default `shell ready`) is in the console
log and, if asked, the PNG exists. That makes it a CI smoke:

```sh
tools/emu/run.sh --expect "shell ready" --screenshot tools/emu/build/home.png --timeout 45
```

Logs land in `tools/emu/build/run-<stamp>.log` (firmware console) and
`…log.emu` (the emulator's own log).

## Files

| file | what it is |
|---|---|
| `run.sh` | merge + boot + marker/screenshot check; `--help` lists every flag |
| `board/metalio-e-ink4-plus.json` | the board: six I2C register files + SD card |
| `board/README.md` | why each register value is what it is, and which are guesses |
| `screenshot.gdb` | GDB template: break on the first refresh, dump the UI canvas |
| `fb2png.py` | 684×1216, stride 88, I1 dump → PNG (zlib only) |
| `mkfat16.py` | blank FAT16 card with `metalio/e-ink/{apps,shared,user}` |
| `build/`, `board/sd.img` | generated, not committed |

## Requirements

* `esp-emu` on `PATH` or in `~/.local/bin` (`ESP_EMU=` overrides).
* A finished core build: `os/build/<dir>/{mos_core.bin,flash_args,…}`.
* esptool — found on `PATH`, in a Python that imports it, or in
  `~/.espressif/python_env/*/bin/python`.
* For `--screenshot`: `riscv32-esp-elf-gdb` (from `~/.espressif/tools/…`).
* For `--rebuild`: ESP-IDF at `$IDF_PATH` (default `~/esp-idf`).

No sudo, no network, nothing written outside `tools/emu/build/` and the board
file's `sd.img`.
