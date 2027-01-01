# Debugging on the device

## Get a log

The USB port is also the serial console, at 115200 baud.

- Any system: `python -m serial.tools.miniterm PORT 115200` (from `pip install pyserial`)
- Windows: `powershell -File tools/firmware/monitor.ps1 -Port COM5 -Out crash.log`

Opening the port can restart the device. Open it first, then reproduce the problem.

**Before you post a log,** remove your Wi-Fi network name and anything else private.

## Out of memory

The device has two kinds of memory, and only one is usually the problem:

- **PSRAM**, 32 MB. Rarely runs out.
- **Internal RAM**, a few hundred KB. The display, Wi-Fi and every task compete for it.

Free PSRAM therefore says nothing about whether the device is healthy. With the default build, the log
reports memory around screen refreshes. Look for:

| in the log | meaning |
|---|---|
| `heap internal=` | free internal RAM |
| largest block | the biggest single piece available; if small, large requests fail even with memory free |
| misses | failed allocations; this should stay at 0 |
| `epd_lcd stream fault` | the display was starved during a refresh, often leaving a grey screen |

For comparison, one measurement on 2026-12-20 showed about 138 KB of internal RAM free after start, with
Wi-Fi connected and no app open. Before the memory settings were tuned it was about 55 KB.

In your report, include the memory lines from just after start, from just before the failure, and which
apps you had opened, in order.

[WIFI-DISPLAY-MEMORY.md](WIFI-DISPLAY-MEMORY.md) lists what was tried and what each setting does.

## Decode a crash

A crash prints a register dump and addresses. Turn them into source lines using the `.elf` file from the
**same build** that is on the device:

```sh
riscv32-esp-elf-addr2line -pfiaC -e os/build/470/mos_core.elf 0x4200abcd 0x42001234
```

Addresses inside an app will not resolve this way, because apps are loaded separately. Name the app and
its version in your report.

`stack overflow` or `Stack protection fault` means a function put too much on its stack. Look for large
local arrays.

## Common traps

- **An app will not open and the log says `stage=busy`:** the previous app did not stop its background
  tasks. Restarting clears it. The bug is in the app that was closed, not the one you opened.
- **Works in the simulator, crashes on the device:** the simulator has a large stack and plenty of
  memory. It cannot find these bugs.
