# Contributing

You need a Metalio E-Ink 4 Plus for most work here. The simulator and emulator catch a lot, but memory
problems, Wi-Fi and the e-ink display only show their real behaviour on the device.

Questions and ideas go in [Discussions](https://github.com/mos-firmware/mos/discussions). Bugs go in Issues, in
the repository they belong to.

## Good ways to help

- **Reproduce a bug.** A clear log with steps is as useful as a fix. See [docs/DEBUGGING.md](docs/DEBUGGING.md).
- **Fix something** from [docs/KNOWN-ISSUES.md](docs/KNOWN-ISSUES.md).
- **Test a pull request** on your device and post what you saw.
- **Look after an area.** People who keep doing good work in one area can be given merge rights for it.
  See [MAINTAINERS.md](MAINTAINERS.md).

New to the code? Start with [docs/SYSTEM-DEVELOPMENT.md](docs/SYSTEM-DEVELOPMENT.md).

## Making a change

1. For anything large, or a visible design change, open an issue first so nobody wastes a week.
2. Fork, branch, and keep the change to one topic.
3. Run `tools/run_host_tests.sh`. If you changed `os/` or `services/`, also build the firmware and boot
   it in the emulator (`docs/EMULATOR.md`) before you flash it.
4. Try it on your device.
5. Open a pull request and fill in what you tested. "Not tested on the device" is fine to say. Claiming
   a test you did not run is not.

You can use any editor or AI tool you like; [AGENTS.md](AGENTS.md) has instructions for AI agents. You are responsible for understanding what you submit.

## Branches and releases

- **`main` is the development branch.** It must always build and pass the tests, but it can still have bugs.
- All changes arrive by pull request from a short-lived branch or a fork.
- **A release is a tag** on `main`, such as `v0.1.0-alpha.1`, made only after that version has been tried on a real
  device. There are no releases yet.
- Once people depend on a release, fixes for it go on a `release/0.1` branch while `main` moves on.

## Rules that keep the device working

- **Internal memory is the scarcest thing we have.** Put large buffers in PSRAM, and never put big
  arrays on the stack: apps start on a 16 KB stack, and one 20 KB function has already caused a reboot.
- **The app interface only grows.** Add fields to the end of `struct mos_api`, never change or reorder
  existing ones. Apps check `MOS_HAS_FIELD` before using newer fields.
- **Never risk people's files.** Write to a temporary file and rename it. If a save fails, the old
  file must survive.
- **It must work offline.** No feature may need an account or a vendor cloud service.
- **Avoid full-screen flashing.** Use partial refreshes, with a full one only when ghosting needs it.
- **Do not edit `vendor/`.** It is the stock firmware. Copy and adapt a file into `os/` if you must.
- Code you bring in needs a compatible licence and an entry in [THIRD-PARTY.md](THIRD-PARTY.md).

Apps live in the [`mos-apps`](https://github.com/mos-firmware/mos-apps) repository. You can also keep an app in your own repository and share the
`.mospkg` file; it does not need to be accepted here.
