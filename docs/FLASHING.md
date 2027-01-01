# Flashing, and getting back to stock

**Only for the Metalio E-Ink 4 Plus (4.7", ESP32-S31).** This replaces the stock firmware. You do it at
your own risk.

> **Status:** this stock-layout build has booted in the emulator but has not yet been confirmed on a
> real device. mOS itself has run on hardware, using a different flash layout. If you are the first to
> try it, please open an issue with your log either way.

You need a USB-C data cable and `esptool` 5 or later (`pip install esptool`). Replace `PORT` with your
port, such as `COM5`, `/dev/ttyACM0` or `/dev/cu.usbmodem101`.

## 1. Back up the whole device. Do not skip this.

```sh
esptool --chip esp32s31 -p PORT -b 460800 read-flash 0x0 0x1000000 my-backup.bin
```

Check that the file is exactly 16,777,216 bytes, and keep a second copy somewhere else. It is your way
back to stock. **Never share it: it contains your Wi-Fi password.**

## 2. Check the flash layout

mOS expects the stock layout. Read yours:

```sh
esptool --chip esp32s31 -p PORT read-flash 0x8000 0xc00 table.bin
python $IDF_PATH/components/partition_table/gen_esp32part.py table.bin
```

`ota_0` must be at `0x80000` with size `5M`, and `font_data` at `0xae4000`. **If not, stop** and open an
issue. This was checked against stock versions 2.0.90 to 2.0.94.

## 3. Flash mOS

From `os/build/470`:

```sh
esptool --chip esp32s31 -p PORT -b 460800 --after watchdog-reset write-flash \
  0xd000 ota_data_initial.bin \
  0x80000 mos_core.bin
```

This writes only the app and the marker that selects it. The bootloader, layout, fonts and settings
stay. Do not use `idf.py flash`; it rewrites more than that.

On Windows, `tools/firmware/flash_mos.ps1` does the same with some checks.

## 4. Watch it start

Open the serial port at 115200 baud (see [DEBUGGING.md](DEBUGGING.md)). A good start ends with
`shell ready`.

## 5. Add apps

A plain build has no extra apps. Build them from `mos-apps`, then either:

- copy the `.mospkg` files to `metalio/e-ink/catalog` on the SD card, and open **Add app**; or
- run `python tools/update-server.py --dir <folder with .mospkg files>` on a PC on the same Wi-Fi, and
  use **Add app > Check for updates**.

## Going back to stock

Write your backup over everything:

```sh
esptool --chip esp32s31 -p PORT -b 460800 write-flash 0x0 my-backup.bin
```

This also restores your old settings. Files on the SD card are not touched.

## If it keeps restarting or the screen is stuck

The chip's own USB loader cannot be overwritten, so a bad flash is normally recoverable:

1. Unplug it, wait a few seconds, plug it back in, and run `esptool --chip esp32s31 -p PORT flash-id`.
2. If `esptool` connects, restore your backup as above.
3. If the port appears and disappears because the device keeps restarting, run the command repeatedly
   until it catches it.

There is no automatic rollback yet: firmware that crashes at start keeps crashing until you reflash it.

## Other layouts

`os/partitions/` also has layouts that keep other firmware installed next to mOS. They rewrite the whole
flash and are not recommended for now.
