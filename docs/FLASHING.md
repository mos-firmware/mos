# Flashing, and getting back to stock

**Only for the Metalio E-Ink 4 Plus (4.7", ESP32-S31).** This replaces the stock firmware and its flash
layout. You do it at your own risk.

> **Status:** mOS with this flash layout has run on the maintainer's device. Nobody else has installed it from
> stock yet. If you do, please open an issue with your log, whether it worked or not.

You need a USB-C data cable, an SD card, and `esptool` 5 or later (`pip install esptool`). Replace `PORT`
with your port, such as `COM5`, `/dev/ttyACM0` or `/dev/cu.usbmodem101`.

## 1. Back up the whole device. Do not skip this.

```sh
esptool --chip esp32s31 -p PORT -b 460800 read-flash 0x0 0x1000000 my-backup.bin
```

Check that the file is exactly 16,777,216 bytes, and keep a second copy somewhere else. **It is your only way
back to stock.** Never share it: it contains your Wi-Fi password.

## 2. Copy the reader fonts to the SD card

Follow [BUILDING.md](BUILDING.md) to make the `install` folder. Copy the **contents** of `install/sdcard` to the
SD card, so the card has `metalio/e-ink/fonts/font.fontpack`. Without it mOS starts, but books cannot be shown.

## 3. Install mOS

In the `install` folder:

```sh
esptool --chip esp32s31 -p PORT -b 460800 --after watchdog-reset write-flash @install_args
```

In PowerShell, put the last part in quotes: `"@install_args"`.

This writes mOS, its recovery app, the bootloader and the new flash layout. Saved settings stay. The stock
firmware is gone until you restore your backup. Do not use `idf.py flash`: it puts mOS in the wrong place.

## 4. Watch it start

Open the serial port at 115200 baud (see [DEBUGGING.md](DEBUGGING.md)). The recovery app runs first, then starts
mOS. A good start ends with `shell ready`.

## 5. Add apps

A plain build has no extra apps. Build them from `mos-apps`, then either:

- copy the `.mospkg` files to `metalio/e-ink/catalog` on the SD card, and open **Add app**; or
- run `python tools/update-server.py --dir <folder with .mospkg files>` on a PC on the same Wi-Fi, and
  use **Add app > Check for updates**.

## Updating mOS later

- **Over Wi-Fi:** put `install/mos.bin` in the folder that `tools/update-server.py` serves, then open
  **Settings > Software update**. It looks for that server on your own network, not on the internet.
- **From the SD card:** copy `mos.bin` to `/firmwares` and use **Settings > Firmwares > Update mOS from SD**.
- **Over USB:** the command in step 3 with `@update_args` instead of `@install_args`. Only for a device that
  already has mOS with this layout. On Windows, `tools/firmware/flash_mos.ps1` does the same and checks first.

## Other firmware beside mOS

**Settings > Firmwares** installs one reader firmware and one writer firmware next to mOS, from `/firmwares` on
the SD card. They must be built for mOS, so that they can return to it; ordinary releases are refused. See
[Companion firmware](COMPANION-FIRMWARE.md).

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

An mOS that crashes at every start keeps crashing until you reflash it over USB.
