# mOS firmware tools

- `make_install.py` — collects a build, the recovery app and the reader fonts into
  one folder to flash. See `docs/FLASHING.md`.
- `flash_mos.ps1` — updates mOS over USB on Windows, after checking the image and
  the device's layout.
- `backup_flash.ps1` — read a full 16 MB flash backup before risky changes.
- `monitor.ps1` — timestamped serial log capture with filters.

The mOS core itself (`os/`) builds with ESP-IDF directly:

```sh
. ~/esp-idf/export.sh
cd os && idf.py -B build/<name> -DIDF_TARGET=esp32s31 build
```

## Older two-slot firmware host

The default is now the four-slot layout (`docs/FLASH-LAYOUTS.md`). These notes are
kept for the two-slot tools and the CrossPoint port.

`flash_host.py <reviewed-artifact-dir> --backup <fresh-16MiB-backup>
--backup-sha256 <hash> --expected-mac <device-mac> --out <new-log-dir>` validates
the reviewed receipt and exact host partition geometry without device access.
Only add `--execute` after explicit full-migration approval. Keep the device in
download mode after making the backup. It verifies identity/density, writes the
table last, reads all flash back and checks images plus preserved NVS/PHY and
reserved sectors. It leaves reset separate so failures stay in download mode.
The 470 migration passed on 2026-12-16; CrossPoint boot/display/return remains
a separate hardware acceptance test for each new SDK/loader pairing. The current
mOS QIO pair and reader port 6 passed boot and listed return on the 470.
Old DIO review bundles are obsolete; execution now requires
`shared_flash_mode: "qio"` in the reviewed receipt. Recovery requires the full saved snapshot,
not an old app-only write at the previous offset.

`check_host.sh --regression` builds the opt-in equal-slot host with an isolated
sdkconfig, runs fault tests, boots Reader/app-sweep diagnostics in the emulator,
then rebuilds diagnostics off and boots the release image. It leaves the normal
`os/sdkconfig` alone. `os/partitions/mos-host.csv` has two 5.5 MiB slots and moves
the existing font pack to `0xb10000`. Bootloader app rollback/anti-rollback must
remain disabled for this initial profile. See the component
[README](../../os/components/firmware/README.md).

`plan_host_migration.py os/build/firmware-host [--backup <16MiB file>]` validates
the built partition table, font capacity, app marker and flash offsets, and emits
artifact hashes plus the device gates. It does no flashing.

A device migration still needs explicit approval, a verified full recovery backup
and a hardware shared-bootloader test. The measured Plus image is 5,752,048 B,
leaving only 15,120 B in a slot. App and fonts move;
vendor app-only rollback ends. Keep NVS at `0x9000`/16 KiB and phy at `0xf000`;
read back writes and commit the partition table last. Do not use the transition
helper or copy only the app to the currently installed vendor table.

### CrossPoint client port

Port format 6 makes **Main menu** a native Home list entry and grid tab,
following [MicroSlate's reader integration](https://github.com/Josh-writes/crosspoint-microslate/blob/773b807a28b12f7fb1f7e0fc2b00d38720c94d0a/src/activities/home/HomeActivity.cpp).
There is no floating header control. The Settings entry and physical Back
shortcut remain. Native routing tests cover optional OPDS/Plugins and host
presence. Hosted builds always refuse their own firmware updates and whole-NVS
formatting, including when host detection fails. Upgrading an older verified build requires
`prepare_crosspoint_host.py <checkout> --pristine <unchanged-pinned-sources>`;
the pristine files must match every original source hash. Subsequent calls are
idempotent and reject edits to emitted files. Version sidecars include `.mos6`.
Measured build: **5,742,128 B**, **25,040 B** slot headroom, SHA256
`afeeb967233f6fb37e48a8e70dd3a24d011db9956911619b873101da95d41903`.
Build/source validation, menu routing and NVS guard tests passed. A device test confirmed
the listed action returns to mOS with the shared mOS-IDF QIO loader. Do not use
the Arduino loader with the DIO mOS app: that pairing crashes during startup.

The source pin is `ea534874bd60074058b8862c0f57bf59def1f0ee`, FreeInk SDK
`99901125a1eee287e120b88d9edc7810fca8b904`, EPDiy
`edc78157fdf20d0ccff405b6e5164d0663acd803` and Lucide
`c81680e066f45b640743ca78ae36cdedda3f0318`. Use a fresh checkout outside the
read-only references, on Linux, with submodules checked out at their gitlink
revisions. Example (network access required):

```sh
mkdir -p ~/mos-hosted
git clone https://github.com/crosspoint-reader/crosspoint-reader \
  ~/mos-hosted/crosspoint-ea534874
cd ~/mos-hosted/crosspoint-ea534874
git checkout ea534874bd60074058b8862c0f57bf59def1f0ee
git submodule update --init --recursive
python3 -m venv ~/mos-hosted/pio-venv
~/mos-hosted/pio-venv/bin/pip install platformio==6.2.0
~/mos-hosted/pio-venv/bin/pip install -r requirements.txt
cd /path/to/mos
bash tools/firmware/build_crosspoint_host.sh
```

`prepare_crosspoint_host.py` checks the original hashes of every file it patches
before changing any file. It is idempotent and refuses changed patched sources.
It copies the client header, emits the marker in a dedicated translation unit,
adds a Settings > General > Return to mOS action and a Home Back/mOS hint, flushes
settings/state/storage before return, hides native update entries beside mOS,
and refuses both lower-level OTA and SD flashing entry points. Upstream data
continues to live in `/.crosspoint`; no folder/progress migration is claimed.
It also guards Arduino's startup recovery: a whole shared-NVS partition erase is
refused beside mOS, while normal page garbage collection remains available.
An NVS initialization error is reported instead of deleting the host's journal
and settings. `test_client_guard.py` exercises the exact emitted wrapper.
JPEGDEC and AnimatedGIF use GitHub commit archives at their original pinned
revisions, avoiding full-history Git clones without changing library contents.

The build uses the pinned `metalio_eink4_plus` environment and a separate
`~/mos-hosted/pio-s31` PlatformIO Core directory. `PIO` and `MOS_S31_PIO_CORE`
override the executable and package directory. After building, the host's actual
validator must accept `firmware.bin` and the tool reports image/bootloader hashes.
An oversized binary fails this command instead of being packaged as installable.
The wrapper also emits `firmware.bin.txt` with the reader version/source pin,
byte count and SHA256. Copy both files to `/firmwares` on the SD card; the host
checks the sidecar before recording its release tag.
Use the plain `firmware.bin`, never `firmware.factory.bin`: the latter includes
the upstream partition table and OTA-data offsets.

Icon generation also needs `rsvg-convert` and Pillow in the build Python. You
can use a private extracted `librsvg2-bin` package under
`~/mos-hosted/tools/rsvg`; the build wrapper adds its `usr/bin` to PATH. Python
requirements may also need installing into the platform's isolated
`~/mos-hosted/pio-s31/penv`. The existing system/other firmware environments need
no changes.

The pinned RC1 archives used here are:

- core: `870e098411ed1bae1a701dcb4a7096179441be800305de41f78c8b081c1fcc95`
- libraries: `de1b30c11f7796151a5dfe5c0afc44e2ae8de1ae614addd413c7aaea8c3c2f55`

The Plus environment requests QIO/oct PSRAM with Arduino/IDF 6.1, while mOS's
existing loader uses DIO. A successful compile or emulator boot does not establish
shared-loader display timing. That remains a hardware gate.

Vendor build/release tools (`release.py`, `merge_firmware.sh`,
`generate_fatfs_cp936.py`, `blank_cloudzao_endpoints.py`, `sync_board_config.py`,
`publish_gitee_release.sh`) live in `vendor/tools/firmware/`; run them from
`vendor/` with the vendor tree as the working root. See
`vendor/tools/firmware/README.md`.
