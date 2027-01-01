# Transfer — files in and out

_2026-12-14. Code: `services/fileshare/` (network), `services/usbdisk/`
(cable), `os/components/shell/shell_transfer.c` (the screen). Entry points: the
**Transfer** tile in the control centre and Settings → Transfer._

The device is a 16 GB flash, 15 GB SD computer in your pocket. This is how files get
on and off it without pulling the card.

## Two transports, one screen

| | Network (Wi-Fi) | USB cable |
|---|---|---|
| What the computer sees | a web page at `http://<device-ip>:8080` | a removable drive (FAT32 SD card) |
| Card ownership | shared: FatFS serves both the device and the browser | exclusive: the PC owns the card |
| Device keeps working | **yes** — books, audio, apps all still read the card | no: `/sdcard` is unmounted and apps are closed |
| USB console (COM port) | unaffected | **off** while connected (the connector switches PHYs) |
| Needs | both devices on the same network | a cable and a USB host |

Closing the Transfer screen never stops either mode. The control-centre tile carries
the state (`Off` / `Network` / `USB active` / `USB waiting`).

## Network transfer

`services/fileshare` runs `esp_http_server` on port 8080, serving exactly one
directory tree: the SD root. The card stays mounted, so this is the only transport
that works while the device is being used.

- Access: the 4-digit code shown on the Transfer screen (`transfer.code`, generated
  with the hardware RNG on first start and persisted). It is accepted as `?k=1234`
  on the first request and then stored as the `mosk` cookie.
- The page has: folder navigation, download, upload (multi-file, progress),
  new folder, rename, delete (recursive for folders), and free/total space.
- Uploads are written to `<name>.mpt` and renamed into place, so an interrupted
  upload never damages the existing file. Free space is checked first when the
  length is known.
- Paths are normalised and rejected if they escape the root (`..`, relative paths,
  components over 200 bytes, control bytes). That logic is pure C and host-tested
  (`services/fileshare/host_test/run.sh`).
- Endpoints: `GET /`, `GET /api/list`, `GET /api/get`, `POST /api/put`,
  `POST /api/mkdir`, `POST /api/rm`, `POST /api/mv`.
- No TLS on the LAN link and no user accounts: treat the code as the password and
  stop the mode when you are done with it.

### 4G: why other computers cannot connect

The modem sits behind carrier NAT. The device's cellular address is on the modem's
private net (e.g. `192.168.10.2`), so:

- the device can **initiate** traffic over 4G (HTTP client, sync, upload);
- a computer on the internet **cannot** connect to it, on any port.

The Transfer screen says so instead of showing a misleading address. Making inbound
4G work needs a rendezvous, one of:

1. **Reverse tunnel (recommended, phase 2).** The device keeps one outbound
   WebSocket/TLS connection to a relay server; the relay exposes a public HTTPS URL and forwards HTTP requests down
   that socket. No inbound port, no public IP, works from any network. Device side
   ~ one socket + a small HTTP/1.1 framing loop; relay side ~100 lines (aiohttp or
   Node).
2. **Provider with a public IP.** Rare on consumer SIMs; confirm with the
   operator before designing around it.
3. **Push sync.** The device uploads/downloads to a server (WebDAV/SFTP/HTTP). Files are
   reachable through that server, not through the device. Useful for "leave the house
   with the day's reading", but it is not "manage the device from anywhere".

Nothing else changes for option 1: the file manager's HTTP surface stays the same,
only the transport in front of it does.

## From a script or coding agent

With the device on a USB cable and running mOS, `tools/device.py` switches network transfer on and off and copies
files. Nobody has to touch the screen. It needs only Python.

```sh
python tools/device.py --port COM9 status
python tools/device.py --port COM9 transfer on
python tools/device.py --port COM9 put app.mospkg /metalio/e-ink/catalog
python tools/device.py --port COM9 transfer off
```

- `ls`, `put` and `get` turn transfer on if needed, and off again afterwards. `put` never replaces a file without
  `--replace`, and reads each file back to check it. There is no delete.
- The command goes over the cable, the files over Wi-Fi. Both need to be on the same network.
- mOS does not go into deep sleep while a computer is on the cable. If it was already asleep with a full battery when
  you plugged it in, wake it once.
- Only the cable can turn transfer on. The device shows a message when it does.
- The answer contains the transfer code. Do not post it.
- USB drive mode cannot be switched this way: it takes the cable away from the console.

The device side is `os/components/shell/shell_cable.c`. One line in, `@mos <number> transfer on|off|status`, gives one
line out, `@mos <number> ok transfer=on url=... code=... end` or `@mos <number> error <reason> end`.

## USB disk mode

`services/usbdisk` hands the raw card to the PC as a USB mass-storage device
(TinyUSB on the S31 HS UTMI port). The S31 has one USB-C connector shared by the
USB Serial/JTAG PHY and the OTG PHY, switched by `ANA_SW` (GPIO36): while disk mode
is active the `USB Serial Device (COMx)` disappears and comes back on stop.

- Eject in the OS before stopping disk mode. An un-ejected unplug can corrupt FAT.
- The `*.mospkg` drop folder is the same tree: copy packages to
  `metalio/e-ink/apps/`, eject, and the runtime installs them.
- Card hand-off is now a HAL contract (`os/interfaces/mos_hal_sd.h`): unmount
  `/sdcard`, re-initialise the card raw at the probing clock (100 kHz fallback),
  hand it over; on the way back, free the raw card and mount `/sdcard` again. The
  old in-component fallback (which leaked the HAL's card and bounce buffer once per
  boot) is gone.
- Build switches for bring-up: `-DMOS_USBDISK_AUTOTEST=ON` (enter at 8 s, leave at
  68 s) and `-DMOS_USBDISK_KEY_TRIGGER=ON` (any key toggles; steals keys, never
  ship).

## Tests

```sh
bash services/fileshare/host_test/run.sh       # path/JSON rules
sh os/components/shell/preview/harness/build.sh     # shell previews
./preview <out> transfer                              # Transfer screen PNG
```

## Device test

1. Flash app-only (`tools/firmware/flash_mos.ps1`), open the control centre, tap
   **Transfer**. The screen shows "File sharing is off" and a 4-digit code.
2. Tap **Start**. The line becomes `http://<wifi-ip>:8080`.
3. On a computer on the same Wi-Fi: open that address, enter the code. Expect the
   folder list, free space, and the device still responsive.
4. Upload a `.mospkg` to `metalio/e-ink/apps/`, and a book anywhere. Download it
   back and compare bytes. Create/rename/delete a folder.
5. While an upload runs, open an app that reads the SD (Music, Reader). It must keep
   working; that is the point of network mode.
6. Stop sharing. Then **Use as USB drive**: the COM port should drop, the drive
   should appear (VID 303A / PID 4002, "mOS USB disk"), and **Stop USB drive**
   should restore `/sdcard` and the console. Re-open Settings to confirm the SD
   footer says "ready".
7. 4G: the Cellular box shows the modem address and the NAT note; it must not claim
   to be reachable.

## Known limits

- One socket at a time is fine, three are allowed; no resume/range support.
- 256 entries per folder in the listing (the page says `trunc`).
- No file preview/thumbnails, no search yet.
- The network page assumes the computer can reach the device: same LAN, or a relay
  as above.
