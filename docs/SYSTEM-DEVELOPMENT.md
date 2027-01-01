# Working on mOS itself

For changes to the firmware: drivers, services, home screen, reader, browser and app support. To write an
app instead, see [Writing an app](https://github.com/mos-firmware/mos-apps/blob/main/docs/APP-DEVELOPMENT.md).

First get a working build ([BUILDING.md](BUILDING.md)), a backup and a flashed device
([FLASHING.md](FLASHING.md)). [ARCHITECTURE.md](ARCHITECTURE.md) shows how the parts fit.

## Where things are

| to change | look in |
|---|---|
| start-up order | `os/main/app_main.c` |
| pins, display, touch, SD card, buttons, power | `os/components/mos_hal` |
| home screen, settings, control centre, keyboard | `os/components/shell` (one `shell_*.c` per screen) |
| widgets and drawing that apps use | `os/components/shell/shell_api.c` |
| loading, installing and updating apps; permissions | `os/components/runtime` |
| book reader | `os/components/reader` and `shell_reader.c`; book parsing is in `vendor/` |
| web browser | `os/components/web`, `web_engine`, and `shell_web.c` |
| settings storage, clock, language | `os/components/services` |
| Wi-Fi and downloads | `services/net` |
| sound, microphone, Bluetooth | `services/audio` |
| camera, SD over Wi-Fi, SD over USB, dictionary | `services/camera`, `fileshare`, `usbdisk`, `dictionary` |
| build settings and memory tuning | `os/sdkconfig.defaults`, `os/sdkconfig.470` |

Parts talk to each other through the headers in `os/interfaces/`.

## Start-up order

`app_main` starts the board, then network, dictionary, settings, audio, app runtime, starter apps, USB
disk, and last the shell. A failed network or audio start is logged and skipped, and the device should
still reach Home. The log line `shell ready` means it did.

## The loop

```sh
tools/run_host_tests.sh runtime              # tests for one part; no argument runs all
cd os && idf.py -B build/470 -DIDF_TARGET=esp32s31 build && cd ..
tools/emu/run.sh --build-dir 470 --screenshot home.png    # must print "shell ready"
```

Then flash only mOS ("Updating mOS later" in [FLASHING.md](FLASHING.md)) and test with the serial log open. Always
boot the emulator before flashing: firmware that crashes at start has to be recovered over USB.

| tool | finds | cannot find |
|---|---|---|
| host tests | logic errors | anything about hardware or memory |
| `sim/run.sh` | layout mistakes in apps | real home screen problems; it uses a mock |
| `os/components/shell/preview/harness/build.sh` | layout mistakes in the real shell | timing, memory |
| emulator | crashes at start, driver order, SD card | true memory pressure, ghosting, real touch |
| device | everything else | |

## Memory rules

Internal RAM is what runs out. See [DEBUGGING.md](DEBUGGING.md) for reading the numbers.

- Large static data: mark it `MOS_PSRAM_BSS` (`os/interfaces/mos_placement.h`). Never use that for data
  touched by an interrupt, by DMA, or while the flash cache is off.
- Large temporary buffers: `heap_caps_malloc(size, MALLOC_CAP_SPIRAM)`, and handle failure.
- Task stacks use internal RAM unless you create them otherwise. Prefer reusing a task to adding one.
- A task that writes settings (NVS) or flash must have an internal-RAM stack. Others can use
  `xTaskCreateWithCaps` with PSRAM.
- Start a service when it is first needed, and give its memory back when it stops.
- Put before and after numbers in your pull request.

## Interface and display rules

- All LVGL calls belong on the UI task. From any other task, wrap them in `mos_display_lock()` and
  `mos_display_unlock()`, or send a request to the UI task.
- Never block the UI task on network, SD card copies or long loops.
- Do not take another lock while holding the display lock if a different task takes them in the
  opposite order.
- Ask for a refresh once, after all changes. Full refreshes flash, so use partial ones.
- The Wi-Fi and display settings in `sdkconfig.470` depend on each other. Read
  [WIFI-DISPLAY-MEMORY.md](WIFI-DISPLAY-MEMORY.md) before changing them.

## Adding something to the app interface

Discuss it in an issue first, because it can never be removed. Then:

1. Add the function at the **very end** of `struct mos_api` in `sdk/include/mos_api.h`, with a comment on
   threads, errors and permissions. Add a `MOS_CAP_*` bit if a device might not support it.
2. Implement it in `os/components/runtime/mos_abi.c`. For drawing and widgets, use
   `os/components/shell/shell_api.c`, plus a `COPY_UI_FIELD` line in `mos_abi_set_ui_group`.
3. A new permission goes in `mos_manifest.c`, `toolbox/check_app.py` and `tools/mospkg/mospkg.py`.
4. Describe it in `sdk/abi_symbols.txt` and `sdk/README.md`.
5. Add it to the simulator (`sim/sim_api.c`) and the test stand-ins (`sdk/host/`), or leave it empty there
   so apps see it as missing.
6. Add tests in `os/components/runtime/host_test`, and a sample in `sdk/samples`.
7. Check that an app built before your change still opens.

## Adding a component or service

Put it in `os/components/<name>` or `services/<name>` with a `CMakeLists.txt`, a short README, and a
`host_test/run.sh`, which the test runner finds by itself. Keep logic in plain C files that do not include
ESP-IDF headers, so it can be tested on a PC.

## Build switches for testing

| switch | effect |
|---|---|
| `-DMOS_EPD_IRQ_DIAG=OFF` | removes the memory and display log lines (on by default) |
| `-DMOS_OFFLINE=ON` | starts without any radio, to tell Wi-Fi problems from others |
| `-DMOS_TEST_BOOT_CRASH=ON` | crashes 8 seconds after start, for testing recovery |

Use a new build folder for each combination.

## Where to start

[KNOWN-ISSUES.md](KNOWN-ISSUES.md) lists what matters most. Good first firmware jobs are the unprotected
widget calls and the missing recovery after a crash at start.
