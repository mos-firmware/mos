# Building mOS

Builds are tested on Linux. On Windows, use WSL2.

## 1. Install ESP-IDF 6.1

```sh
git clone -b v6.1 --recursive https://github.com/espressif/esp-idf ~/esp-idf
cd ~/esp-idf
./install.sh esp32s31
```

## 2. Get the source

Clone this repository, then fetch the stock firmware it builds against (a large download):

```sh
cd mos
git submodule update --init
```

## 3. Patch ESP-IDF

mOS is tested with a stock fix that stops SD card write errors from being hidden:

```sh
cd ~/esp-idf
patch -p1 --fuzz=3 < /path/to/mos/vendor/patches/esp-idf/sdmmc-preserve-write-error.patch
```

## 4. Build

```sh
. ~/esp-idf/export.sh
cd /path/to/mos/os
idf.py -B build/470 -DIDF_TARGET=esp32s31 build
```

Then build the small recovery app, which installs mOS updates, and collect everything to flash:

```sh
(cd recovery && idf.py -B build -DIDF_TARGET=esp32s31 build)
cd ..
python3 tools/firmware/make_install.py os/build/470 --out install
```

`make_install.py` checks the build and fills the `install` folder. Next: [FLASHING.md](FLASHING.md).

A plain build gives you the right settings: the [four-slot flash layout](FLASH-LAYOUTS.md), which **Software
update** and **Firmwares** need, Wi-Fi on, cellular off, extra memory
logging on, and the tuned memory settings in `os/sdkconfig.470`. **Do not drop that file.** Without it,
Wi-Fi breaks the display.

If you change an `sdkconfig` file, use a new build folder and delete `os/sdkconfig`, because ESP-IDF
keeps the old values there.

## Options

| option | default | effect |
|---|---|---|
| `-DMOS_STARTER_APPS_DIR=<folder>` | none | build `.mospkg` files in that folder into the firmware |
| `-DMOS_WIFI_ONLY=OFF` | on | include cellular (untested) |
| `-DMOS_EPD_IRQ_DIAG=OFF` | on | remove the memory and display logging |

## Test without a device

```sh
tools/run_host_tests.sh                       # needs only a C compiler
sim/run.sh                                    # draws the sample apps to PNG files
tools/emu/run.sh --build-dir 470              # boots the real firmware in Espressif's emulator
```

`sim/run.sh` uses the copy of LVGL that the firmware build downloads. The emulator needs `esp-emu`; see
[EMULATOR.md](EMULATOR.md).
