# For AI coding agents

mOS is ESP-IDF 6.1 firmware for one device, the Metalio E-Ink 4 Plus (ESP32-S31). Written mostly in C with LVGL 9.5.
The person you work for is responsible for what you submit. Read [CONTRIBUTING.md](CONTRIBUTING.md) first; its
rules apply to you too.

## Find your way

`docs/SYSTEM-DEVELOPMENT.md` maps each feature to its folder. Most components and services have a README. Open
only what the task needs.

## Check your work (Linux)

```sh
tools/run_host_tests.sh <part>      # leave out <part> to run everything
. ~/esp-idf/export.sh
(cd os && idf.py -B build/470 -DIDF_TARGET=esp32s31 build)
tools/emu/run.sh --build-dir 470    # must print "shell ready"
```

Shell screens: `os/components/shell/preview/harness/build.sh` writes PNG files. Look at them.

## Copy files to the device

With the device on a USB cable, `python tools/device.py --port PORT put <files> <folder>` turns file transfer on,
copies, and turns it off again (`docs/TRANSFER.md`). Ask before you replace files.

## Never

- Flash, erase or write to a device unless the person asked for that exact step. Before the first flash, they
  need a full backup (`docs/FLASHING.md`).
- Flash a build made for one flash layout to a device that uses the other (`docs/FLASH-LAYOUTS.md`).
- Edit `vendor/`. It is the stock firmware, as a submodule.
- Change or reorder existing fields in `sdk/include/mos_api.h`. Add to the end only.
- Say something works on the device when only PC tests or the emulator ran.
- Commit passwords, Wi-Fi names, device addresses or logs that contain them.

## Common mistakes

- Large local arrays. Apps and the UI start on a 16 KB stack. The PC tests will not catch an overflow.
- Large buffers in internal RAM. Use PSRAM (`MOS_PSRAM_BSS` or `MALLOC_CAP_SPIRAM`).
- Calling LVGL from a background task without `mos_display_lock()`.
- Changing Wi-Fi or memory settings in `os/sdkconfig.470` one by one. They depend on each other; read
  `docs/WIFI-DISPLAY-MEMORY.md`.
- Full-screen refreshes for small changes. They flash.
