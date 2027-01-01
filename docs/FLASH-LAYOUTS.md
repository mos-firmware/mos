# Flash layouts

The flash chip is 16 MB. mOS supports two ways of dividing it.

| layout | file | for |
|---|---|---|
| **four-slot** (default) | `os/partitions/mos-triple.csv`, `os/sdkconfig.fourslot` | everyone: mOS with Wi-Fi updates, beside one reader and one writer firmware |
| **stock** | `os/partitions/mos.csv` | tests only: keeps the stock layout, but has no **Software update** or **Firmwares** |

To build for the stock layout, use a separate build folder:

```sh
idf.py -B build/stock -DSDKCONFIG=build/stock/sdkconfig -DIDF_TARGET=esp32s31 \
  "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.470" -DMOS_FIRMWARE_HOST=OFF -DMOS_FONTS_ON_SD=OFF build
```

**Never flash a build made for one layout to a device that uses the other.** Changing layout rewrites the whole
chip and needs a full backup first.

## The four-slot layout

| region | offset | size | holds |
|---|---|---|---|
| nvs, otadata, phy | 0x9000 | 16 KB, 8 KB, 4 KB | settings and start-up choice |
| ota_0 | 0x010000 | 4.5 MiB | mOS |
| ota_1 | 0x490000 | 5.625 MiB | a reader firmware, such as CrossPoint or CrossInk |
| ota_2 | 0xA30000 | 5 MiB | a writer firmware, such as MicroSlate |
| factory | 0xF30000 | 768 KiB | the recovery app |
| coredump | 0xFF0000 | 64 KB | crash data |

mOS gets the smallest firmware slot because its apps live on the SD card. There is no room for the font pack, so
the reader loads `/metalio/e-ink/fonts/font.fontpack` from the card. `tools/firmware/make_install.py` prepares it
at half the original size, which also halves load time.

**Never use `idf.py flash` with this layout.** ESP-IDF would write mOS over the recovery app. Write mOS to
`0x10000`, as [FLASHING.md](FLASHING.md) does.

## How mOS updates itself

A program cannot overwrite the slot it runs from, and two mOS slots do not fit. So a small recovery app does it:

1. mOS checks the new image, saves it on the SD card and records its size and SHA-256.
2. mOS clears the start-up choice and restarts. It refuses if there is no valid recovery app.
3. The recovery app (`os/recovery`) checks the saved file, writes it to ota_0 with the first sector last, reads
   it back, and restarts into it.
4. If the card is missing or the file is bad, the old mOS or the recovery app stays in place.

Limits: the recovery app shows nothing on the screen, only on the serial port. It also cannot notice that a valid
mOS crashes at every start.

`tools/firmware/test_recovery_emu.py` runs six update scenarios in the emulator, including power loss while
writing. `tools/firmware/README.md` explains how other firmware is prepared for a slot.
