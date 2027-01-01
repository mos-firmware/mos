# services (W28) — settings, clock, locale

Implementation of `os/interfaces/mos_services.h`: persisted settings, UTC
clock, language, toasts, keep-awake and the keyboard poll stub.

Host tests: `bash host_test/run.sh` (plain `cc`, no ESP-IDF).

## Settings storage

- **NVS namespace: `mos`.** String values only; integers are stored as decimal
  strings so the app ABI `setting_get()` reads the same data.
- Every `set()` calls `nvs_commit()`, so a value survives a power cut.
- NVS keys are limited to **15 bytes**. Logical keys can be longer
  (`display.home_variant` is 20), so `mos_settings_nvs_key()` stores short
  keys made of `[A-Za-z0-9._-]` verbatim and everything else as
  `h` + 14 lowercase hex digits of an FNV-1a 64 hash.
- Logical keys: 1..63 bytes, printable ASCII, no spaces. Invalid keys,
  NULL values and values longer than 3900 bytes are refused with a
  `operation=settings ...` log line.
- `nvs_flash_init()` is called lazily; it is idempotent and a second call is
  harmless. If the **shared** NVS partition (vendor firmware still uses the same
  16 KB `nvs` partition during the transition) needs an erase, the service logs
  `result=nvs_needs_erase` and keeps running without settings instead of
  erasing vendor data.

Known settings used by the core:

| key | type | default | owner |
|---|---|---|---|
| `display.home_variant` | int 0..2 | 1 | shell (stored as hash) |
| `ui.clock24` | int 0/1 | 1 | shell |
| `reader.title`, `reader.chapter`, `reader.percent` | string/int | — | shell home |
| `locale.language` | string | `en-US` | services |
| `locale.tz_offset_min` | int minutes east of UTC | `0` | services |

## Clock

`mos_svc_time()` returns UTC epoch seconds, sources in order:

1. **System clock**, normally set by SNTP (`esp_netif_sntp`, server
   `pool.ntp.org`) once the Wi-Fi station has an IPv4 address. The client polls
   hourly (`CONFIG_LWIP_SNTP_UPDATE_DELAY`) and is restarted immediately after a
   reconnect. SNTP is only initialized when Wi-Fi is up, so offline boot never
   blocks or fails.
2. **PCF8563** at I2C address `0x51` on the HAL's shared bus (port 1, 100 kHz).
   It is attached with `i2c_master_get_bus_handle()`, so the HAL keeps
   ownership; no second bus is created. VL (oscillator stopped) or an
   out-of-range calendar is rejected. The first valid read seeds the system
   clock with `settimeofday()`, so `localtime_r()` and the app ABI
   `time_epoch()` work before the first network sync (step 1 then returns that
   seeded value).
3. **0** when neither is available.

The RTC is read-only today: a successful SNTP sync does not write it back.
Writeback needs a policy decision (which source is authoritative, and whether
the transition firmware should touch the vendor's calendar at all), so it is
left for later. Offline boots keep whatever the RTC has been counting.


`mos_svc_local_time()` adds `locale.tz_offset_min` (clamped to ±840). The offset
is also applied to the process `TZ`, which is why the shell's existing
`localtime_r()` clock already honors it without touching the shell.

`mos_svc_format_clock()` is a pure formatter ("HH:MM" / "h:MM"); it has no
device dependencies and is covered by the host tests.

Threading: `mos_svc_time()` is cheap and non-blocking after bring-up. The RTC
read takes a 50 ms mutex and the I2C driver's own serialization; it is fine from
the UI thread at status-bar cadence, not for tight loops.

## Other calls

- `mos_svc_language()` returns a stable static string, cached and invalidated
  when `locale.language` changes.
- `mos_svc_toast()` is delegated to `mos_shell_toast()`; call it on the UI
  thread only (LVGL).
- `mos_svc_keep_awake()` forwards to `mos_hal_keep_awake()` (a no-op today).
- `mos_svc_keyboard_poll()` always returns false and logs once at init that the
  physical BLE HID host is not built yet.
- `mos_svc_init()` is optional and idempotent; every entry point initializes
  lazily. `app_main` can call it after `mos_hal_init()` for deterministic boot
  logs.

## Tests

`host_test/run.sh` covers:

- key validation (length, charset) and the 15-byte NVS key mapping,
- settings defaults, string/int round-trips, buffer-too-small, INT32_MIN/MAX,
- persistence: a file-backed fake NVS is re-read by a fresh store ("reboot"),
- strict integer parsing (`+5`, `12x`, overflow rejected),
- civil-time conversion (leap day, ranges, weekdays) and clock formatting at
  fixed epochs with UTC, +5:30, +8:00 and -5:00 offsets, 12 h and 24 h.

## What needs a device

- Real NVS on the shared 16 KB partition: that `set()` survives a power cycle,
  including the hashed `display.home_variant`, and that a nearly full vendor
  NVS reports an error instead of erasing.
- PCF8563: VL handling, calendar decode, and that the shared bus is acquired
  cleanly alongside touch/gauge traffic.
- SNTP: first sync after Wi-Fi connects, hourly refresh, restart on reconnect.
- The process `TZ`: that the shell status bar shows the same local time as
  `mos_svc_local_time()`, including a negative offset that crosses midnight.
- `mos_shell_toast()` (LVGL thread) and `mos_hal_keep_awake()`.

## Reboot test on device

1. Change Settings > Home layout (writes `display.home_variant`).
2. Power-cycle and return to Settings: the same layout is selected; the boot
   log has `services ready nvs=1`.
3. After Wi-Fi connects: `time: SNTP synced`; the status-bar clock matches
   local time. Disconnect Wi-Fi, reboot: the clock comes from the RTC before
   the network (`time: system clock seeded from RTC`) or shows `--:--` if the
   RTC is absent/untrusted.
4. Erase/inspect NVS from the device shell (`nvs_tool`) if available: the
   `mos` namespace contains `h...` for long keys, not `display.home_variant`.

## Follow-ups outside this component

- `os/main/app_main.c`: optionally call `mos_svc_init()` after
  `mos_hal_init()` (and before `mos_net_init()` is fine) so the boot log shows
  `services ready nvs=… rtc=…` deterministically. Every entry point already
  initializes lazily, so this is not required.
- `os/components/shell/shell_ui.c`: `format_clock()` can now call
  `mos_svc_format_clock(mos_svc_time(), tz_offset, clock24, ...)` instead of
  doing `localtime_r()` itself. Today it is already correct because services
  applies `locale.tz_offset_min` to the process `TZ`; switching would make the
  dependency explicit and remove the TZ side effect.
- `os/components/mos_hal`: there is no public RTC call. Services attaches to
  the existing bus with the IDF API (`i2c_master_get_bus_handle`) and uses only
  `MOS_I2C_PORT`/`MOS_I2C_HZ` from `mos_board.h`; if the HAL later grows
  `mos_hal_rtc_epoch()`, services should use it and drop the direct I2C use.
