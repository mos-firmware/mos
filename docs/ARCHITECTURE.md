# How mOS fits together

```
apps        installed from .mospkg files, run from the SD card's copy
sdk         mos_api.h: the only thing an app may call
runtime     loads apps, checks permissions, starts and stops them    os/components/runtime
shell       home screen, settings, control centre, book reader UI    os/components/shell
services    network, audio, camera, file sharing, USB disk           services/
drivers     display, touch, SD card, power, buttons                  os/components/mos_hal
stock code  e-ink driver and book engine                             vendor/ (submodule)
```

- **One firmware, one app at a time.** Home always returns to the shell.
- **Apps are native code** loaded into PSRAM. They receive one table of functions, `struct mos_api`.
- **Apps are not isolated.** There is no memory protection, so a bad pointer in an app can crash the
  whole device. Permissions limit which functions work, not what memory an app can reach.
- **The app table only grows.** Old apps keep working because fields are never moved or changed.
- **The book reader and web browser are part of the firmware,** not apps.
- **Apps share data through files** in a public folder on the SD card
  ([USER-AREA-CONTRACT.md](USER-AREA-CONTRACT.md)) and by asking the system to open something in another
  app ([INTENTS.md](INTENTS.md)). They never include each other's code.

Each folder under `os/components/` and `services/` has a README with its details.
The app interface is described in [`sdk/README.md`](../sdk/README.md). To change the firmware, see
[SYSTEM-DEVELOPMENT.md](SYSTEM-DEVELOPMENT.md).
