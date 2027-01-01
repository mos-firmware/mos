# Companion firmware

A companion is a complete firmware that runs next to mOS on the Metalio E-Ink 4 Plus: one **reader** and one
**writer** at a time. mOS starts it from Home, and its own Home entry returns to mOS.

| Firmware | Role | In this organization | Original project |
|---|---|---|---|
| CrossPoint | reader | [crosspoint-reader](https://github.com/mos-firmware/crosspoint-reader) | [crosspoint-reader/crosspoint-reader](https://github.com/crosspoint-reader/crosspoint-reader) |
| MicroSlate | writer | [microslate-firmware](https://github.com/mos-firmware/microslate-firmware) | [Josh-writes/microslate-firmware](https://github.com/Josh-writes/microslate-firmware) |

To install one, follow `MOS.md` in its repository. There is no download inside mOS yet.

## Ask to join

Make the mOS version on a branch in **your own** repository. When it meets the rules below, open an
[issue](https://github.com/mos-firmware/mos/issues) with a link to the branch and the results of your device test.
If the maintainer accepts it, they fork it into this organization. Your project stays yours.

## What it must do

1. **Run on this device:** the screen, touch, buttons, SD card and sleep work on the 4.7" ESP32-S31 model.
2. **Be recognised by mOS:** copy [mos_firmware_switch.h](../sdk/include/mos_firmware_switch.h) without changes, and
   use `MOS_FIRMWARE_APP(id, name, MOS_FW_DEVICE)` once. mOS only accepts ids it knows, so ask for yours in the issue.
3. **Return to mOS:** call `mos_fw_switch_begin()` early at start. Show a **Home** entry in every main menu, which
   saves the user's work and then calls `mos_fw_return_home()`.
4. **Never write firmware:** hide and block every update path of its own, over Wi-Fi, SD and USB.
5. **Protect shared settings:** never erase the whole settings area (NVS). mOS uses it too.
6. **Fit its slot:** at most 5.625 MiB for a reader or 5 MiB for a writer, built with QIO flash mode.
7. **Have an open source licence** that allows a fork and ready-made builds.
8. **Build from public sources** with the steps in its `MOS.md`.

## Test before you ask

On a real device: install it from **Settings > Firmwares**, start it, do its main job, let it sleep and wake, return to
mOS, then start it again. Check that your files and the mOS settings are still there.
