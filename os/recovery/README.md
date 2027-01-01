# mOS recovery

Factory-slot updater for the reader+writer layout (`os/partitions/mos-triple.csv`).
It is the only writer of `ota_0` after migration, because mOS cannot overwrite the
slot it is running from. Design and rationale: `docs/FLASH-LAYOUTS.md`.

## What it does

The bootloader starts it when otadata is empty or invalid (mOS erases otadata to
hand off an update) and falls back to it when the selected image fails to verify.

1. **Request pending** (`mos_fw`/`hostupd` in NVS: size and SHA256): wait up to a
   minute for the SD card, open `/metalio/e-ink/firmwares/<hash>.bin`, check it
   with the same strict validator as the host (`firmware_core.c`: S31 chip,
   `mos` marker, checksum, appended hash, at most 4.5 MiB, hash equals the
   request), erase and write `ota_0` first sector last, read back, verify with
   IDF, select `ota_0`, clear the request, restart.
2. **No request, or the update did not apply:** if `ota_0` verifies, select it.
3. **Nothing bootable:** scan `/firmwares` then the saved-copy folder on SD for a
   valid mOS image, forever. Copying `mos.bin` to `/firmwares` recovers a device.

The request is cleared only after `ota_0` is written and selected, so an
interrupted update resumes on the next boot. It never touches the reader or
writer slots, and never erases NVS.

No display: output is serial only. No boot-loop guard yet.

## Build

```sh
. ~/esp-idf/export.sh
cd os/recovery
idf.py -B build -DIDF_TARGET=esp32s31 build      # build/mos_recovery.bin, about 302 KB
```

It must be QIO/80 MHz/16 MB to match the shared mOS bootloader
(`sdkconfig.defaults`), and must stay under 768 KiB. It carries the `mos-recovery`
marker at image offset `0x120`; mOS refuses to start an update unless the factory
slot holds that marker. Flash it at `0xf30000` with explicit offsets; never
`idf.py flash` (and never flash mOS with it: IDF would target the factory slot).

## Test

`tools/firmware/test_recovery_emu.py` boots it in esp-emu against a real flash
layout and FAT card (six scenarios; see the proposal). Linux only:

```sh
. ~/esp-idf/export.sh
python3 tools/firmware/test_recovery_emu.py --mos-build os/build/<triple build> \
    --recovery os/recovery/build/mos_recovery.bin
```

`<triple build>` is an mOS build with `-DMOS_FIRMWARE_HOST=ON -DMOS_FONTS_ON_SD=ON`
and `partitions/mos-triple.csv`. `tools/emu/mkfat_tree.py` builds the card images.

Shared code: `os/components/firmware/firmware_core.c` (validator and writer) and
`firmware_layout.h` (slot sizes and the `hostupd` wire format) are compiled in
directly, so a change there affects both mOS and this app.
