# mOS

Community firmware for the **Metalio E-Ink 4 Plus** (the `470`, ESP32-S31): a home screen, a book
reader, settings, and apps you can install one at a time.

> **Early alpha. Expect crashes.** Apps have bugs, and the device can run out of memory. Only flash it
> if you are comfortable with `esptool` and have a full backup. This is not a phone you can rely on for
> emergency calls.

This project is for **developers who own the device**. Pick your path:

| I want to | read, in this order |
|---|---|
| **write or fix an app** | [Flash mOS](docs/FLASHING.md), then [Writing an app](https://github.com/mos-firmware/mos-apps/blob/main/docs/APP-DEVELOPMENT.md) |
| **work on mOS itself** | [Build](docs/BUILDING.md), [flash](docs/FLASHING.md), then [Working on mOS itself](docs/SYSTEM-DEVELOPMENT.md) |
| **test and report bugs** | [Flash mOS](docs/FLASHING.md), then [Debugging](docs/DEBUGGING.md) |

There are no ready-made downloads yet, so for now everyone has to build the firmware once.

Questions and ideas are welcome in [Discussions](https://github.com/mos-firmware/mos/discussions).

Then see the [known issues](docs/KNOWN-ISSUES.md) and [how to contribute](CONTRIBUTING.md).

## Repositories

| repo | what it holds |
|---|---|
| `mos` (this one) | firmware, system services, app SDK, simulator and tools |
| [`mos-apps`](https://github.com/mos-firmware/mos-apps) | the apps: Notes, Files, Games, Wikipedia and others |

## What's in here

```
os/         the firmware: drivers, app runtime, shell, book reader, web browser
services/   audio, camera, cellular, dictionary, file sharing, network, USB disk
sdk/        the app interface (mos_api.h), app compiler and samples
sim/        renders apps to images on a Linux PC
tools/      flashing, serial logs, emulator, app packaging, Wi-Fi updates
toolbox/    create and check an app
docs/       guides, design and interface contracts
vendor/     the stock CloudZao firmware, as a pinned git submodule
```

mOS replaces the stock interface but still compiles parts of the stock firmware: the e-ink display
driver and much of the book engine. That code is not copied here. `vendor/` points at CloudZao's own
repository, fixed to version 2.0.90.

## Supported hardware

Only the Metalio E-Ink 4 Plus (4.7", ESP32-S31). Do not flash it to the older 3.97" Metalio E-Ink 4 or
any other device; the pins and display are different.

## Licence

MIT. See [LICENSE](LICENSE) and [THIRD-PARTY.md](THIRD-PARTY.md). mOS is not affiliated with Metalio or
CloudZao.
