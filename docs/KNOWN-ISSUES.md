# Known issues

As of 2026-12-26. Once issues are open on GitHub, that list replaces this one.

## Most important

1. **Running out of memory.** The device runs out of internal RAM in everyday use. Tuning improved the
   idle numbers, but the owner still sees failures across apps. We need logs that show which app and
   which steps, a memory budget per app, and a clear message instead of a crash.
   Start with [DEBUGGING.md](DEBUGGING.md).
2. **Bugs in most apps.** The apps pass their PC tests, but many have had little or no testing on the
   device.
3. **Apps can corrupt the interface from background tasks.** Found by reading the code, not yet
   reproduced. In `shell_api.c` only the canvas calls and `display_refresh` take the display lock. Widget
   calls such as `set_text` do not, although the comments there and in `mos_abi.c` say they are safe. Timer
   and Voice Notes update labels from a background task, so this could cause random crashes. Adding the lock
   to every call is not enough by itself: some apps hold their own mutex while drawing, which could then
   freeze the device.
4. **No recovery from a crash at start.** If new firmware crashes before the home screen, it keeps
   crashing until you reflash it over USB.
5. **Nobody but the maintainer has installed it from stock yet.** See [FLASHING.md](FLASHING.md).

## Built, but not confirmed on a device

- Bluetooth headphones: finding, connecting, sound while Wi-Fi is busy, reconnecting
- Downloading a full firmware update over Wi-Fi after the updater crash fix
- Web browser on real sites
- Downloadable reader fonts, and text selection inside books
- Lurk with live Reddit, and Wikipedia 0.4.2 opening without a crash

## Not working or not built

- Cellular data, calls and messages: code exists but is untested, and is off by default
- Bluetooth keyboards
- `tools/firmware/check_host.sh`, an optional test for an older two-slot layout, stops because it expects the
  calculator package inside this repository. Apps now live in `mos-apps`. The normal build is not affected.
- Battery life has not been measured
- Low-power sleep is new and has run on only one device. mOS sleeps after 5 minutes unused, turns Wi-Fi off
  a minute later, then stops the chip (light sleep, `mos_hal_sleep.cpp`) and powers off after 30 minutes asleep
  on battery, or 10 if light sleep does not work (`shell_power.c`). The audio chip, touch and SD card stay
  powered. Hold the lower side button for 3 seconds to power off at once. An empty battery (3.3 V, or 3.1 V
  whatever is running) shuts the device down.
- Two rare app install problems: opening an app while it is being installed, and an update whose file
  renames fail twice in a row

## Good places to start

- mReader and QR Scanner showed a robot picture instead of their own icons in the emulator. Find out why.
- Use one app for ten minutes with the log open, and report what breaks.
- Measure free internal RAM before opening, while using, and after closing each app.
- Check one entry in [BUG-LEADS.md](BUG-LEADS.md). They come from reading the code and are unconfirmed.
