# services/usbdisk — USB disk mode (W35)

The microSD card, exposed to a PC over the USB-C cable as a USB mass-storage
device. Copy `*.mospkg` into `metalio/e-ink/apps/`, eject, and the runtime
installs them (`mos_runtime_install_pending()` runs on exit / on eject).

Ported from the vendor's "virtual U disk"
(`main/boards/common/storage/usb_virtual_disk.cc`), with the vendor UI, power
policy and `SdCardManager` coupling removed and the core's runtime/HAL used
instead.

## Pieces

| file | job |
|---|---|
| `os/interfaces/mos_usbdisk.h` | public contract: state, errors, status text |
| `mos_usbdisk.c` | request queue, worker, app/audio hand-off, autotest, key trigger |
| `usbdisk_sd.c` | SD arbitration: VFS ⇄ raw `sdmmc_card_t` |
| `usbdisk_msc.c` | esp_tinyusb MSC gadget, descriptors, S31 connector switching |
| `idf_component.yml` | pulls `espressif/esp_tinyusb` (S31 only) |

`CONFIG_TINYUSB_MSC_ENABLED` + `CONFIG_TINYUSB_MSC_BUFSIZE` +
`CONFIG_TINYUSB_MSC_MOUNT_PATH` and `CONFIG_FATFS_VOLUME_COUNT=4` live in
`os/sdkconfig.defaults`. Without MSC the component compiles to stubs and
`mos_usbdisk_supported()` returns false.

## State machine

```
IDLE --enter()--> ENABLING --ok--> ACTIVE ----host detach----> WAITING
  ^                   |              ^                            |
  |                   | fail         | host attach                |
  |                   v              +<---------------------------+
  +--exit()-- DISABLING <--exit()----+
                 |
                 +--fail--> ERROR
```

- `ENABLING`: close the running app (through `mos_shell_home()`, so the ELF is
  unloaded on the UI task), stop SD playback, unmount `/sdcard`, probe the raw
  card, install MSC + the device stack, switch the connector, hand the card to
  the host.
- `ACTIVE`: the PC owns the card. `/sdcard` is not mounted on the device and
  `mos_hal_sd_ready()` is stale — callers must check `mos_usbdisk_active()`.
- `WAITING`: the gadget is up but the PC detached/ejected; the card is mounted
  back on the device (inside the MSC storage) and pending packages are
  installed. Plugging in again hands it over without a reboot.
- `DISABLING` → `IDLE`: stop MSC, take the card back, remount `/sdcard`, install
  pending packages.

`enter()`/`exit()` are asynchronous: they validate and queue, the worker does
the work. `mos_usbdisk_wait()` (tests) blocks until the worker is idle;
`mos_usbdisk_state()`/`mos_usbdisk_last_error()`/`mos_usbdisk_status_text()`
are the UI view.

## Console

The S31 has one USB-C connector shared by the USB Serial/JTAG PHY (the debug
port Windows sees as `USB Serial Device (COMx)`) and the high-speed UTMI OTG
PHY, switched by `ANA_SW` (GPIO36: low = OTG, high = console). While disk mode
is active **the COM port disappears**; it comes back on exit, which is why the
vendor and this module re-arm the USJ pads and wait ~250 ms for the host to see
a clean detach before switching back.

The build's primary console is UART0 (`CONFIG_ESP_CONSOLE_UART_DEFAULT`,
115200), so `ESP_LOG*` keeps working during disk mode; only the USJ secondary
console is gone. Logs from this module use the tags `usbdisk`, `usbdisk.sd`,
`usbdisk.msc`.

## SD arbitration

The card must have exactly one owner. The move is a HAL contract
(`os/interfaces/mos_hal_sd.h`), implemented in `mos_hal_sd.c`:

```c
int mos_hal_sd_release_for_msc(sdmmc_card_t** out_card); /* unmount /sdcard, probe the card raw, hand it over */
int mos_hal_sd_reclaim_after_msc(void);                  /* free the raw card, mount /sdcard again */
```

`usbdisk_sd.c` is now only the adapter around that pair: it remembers the card that
is out and reports a failure reason. The earlier fallback — releasing the boot mount
by path and probing the card into its own struct — orphaned the HAL's card and its
4 KB DMA bounce buffer once per boot, and is gone. `mos_hal_sd_ready()` is false
while the card is out, which is the truth the UI shows.

## Bring-up builds

```
idf.py -B build/w35 -DMOS_USBDISK_AUTOTEST=ON build    # enter at 8 s, leave at 68 s
idf.py -B build/w35 -DMOS_USBDISK_KEY_TRIGGER=ON build # any HAL key toggles disk mode
```

`MOS_USBDISK_KEY_TRIGGER` polls `mos_hal_key_poll()`, which has a single
consumer: it **steals** key events from the shell. Bring-up only, never ship.

## Hardware test

1. Flash the build (app-only, `docs/FLASHING.md`).
2. Wait 8 s after boot: the log shows
   `usbdisk: autotest: disk mode in 8000 ms` then
   `usbdisk.msc: gadget up: card exposed to the host`, and the USB-Serial-JTAG
   COM port disappears (UART0 keeps logging).
3. Windows: a new removable drive appears (VID 303A, PID 4002, "Mos USB disk").
   It must be the existing 15 GB FAT32 card — **do not format it** if Windows
   offers to.
4. Copy `*.mospkg` into `metalio/e-ink/apps/`, then eject.
5. At 68 s the device takes the card back, logs
   `usbdisk: state=idle` and installs the packages
   (`runtime: operation=install source=... result=ok`).
6. Without the autotest: open the shell's **Transfer** screen
   (control centre tile or Settings → Transfer) and use **Use as USB drive** /
   **Stop USB drive**; check `mos_usbdisk_status_text()` on the screen.
