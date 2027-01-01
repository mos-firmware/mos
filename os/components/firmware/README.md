# Standalone firmware host (experimental)

Owner: OS firmware component; consumers: shell Home/Settings, boot readiness,
standalone reader ports. Outcome: select a compatible SD image, verify and save
it, install it in the peer slot, and return through the firmware's mOS entry.

This is opt-in (`MOS_FIRMWARE_HOST=ON`) and fails closed on the transition table.
The normal build keeps the transition layout. The 470 migrated to the host
layout on 2026-12-16 with explicit approval and verified full readback.
The current shared profile requires QIO in both mOS and its mOS-IDF bootloader;
the component rejects a DIO host configuration. `check_host.sh` configures that
isolated profile and warn-level loader logging to fit the existing 24 KiB budget.
The current pair boots both apps, and a device test confirmed the listed reader return.

## Contract and storage

`sdk/include/mos_firmware_switch.h` is independent of the installable-app ABI.
The 136-byte descriptor at image offset `0x120` has magic `MOSWITCH`, format 1,
zero flags/reserved, id/name and exact comma-separated device tokens. Host id:
`mos`. Device: `metalio_eink4_plus`. Distinct magic deliberately rejects existing
MicroSlate images that have no mOS return hook. A marker declares compatibility;
it does not authenticate an image. Standalone firmware has full device access.

The client retains its descriptor with `mos_fw_switch_begin()`, detects mOS in
the other OTA partition, returns with `mos_fw_return_home()` and guards **all**
of its updaters with `mos_fw_self_update_allowed()`. Ports must finish their own
writes before returning. Slot labels never identify which slot is home. Boot
selection uses IDF, and persists until the other firmware selects its peer.

Sources: `/sdcard/firmwares/*.bin` (plain app binaries, not merged flash images).
Names are bounded ASCII basenames; the picker shows up to 32. Images require an
S31 chip id, the device marker, an app descriptor, valid segment bounds, XOR
checksum and appended SHA256, and must fit `0x580000` bytes. Signed images and
images without the switch contract are outside this initial profile.
An optional `<image>.bin.txt` sidecar supplies three whitespace-separated fields:
human release tag (up to 32 ASCII letters/digits/`._+-`), size, and full-file
SHA256. Its size/hash must match the image or installation is refused before
erasure. This avoids presenting Arduino's framework hash as the reader version.
Without a sidecar, Settings uses the app descriptor's build version.

Saved copies: `/sdcard/metalio/e-ink/firmwares/<sha256>.bin`, hashed over the
complete file. A temporary copy is flushed, closed, reopened and verified before
rename. Old saved copies and firmware data are retained. NVS namespace `mos_fw`
has one versioned journal blob containing image metadata/hash, original host
address and, during a host update, the incoming host's size/hash. No state is
inferred from filenames or an unverified sidecar.

Install writes the journal before erasing the peer slot. Sector zero is erased
first and written last. The whole slot is cleared, the image is read back and
hashed, and IDF verifies chip revision/security/load-address rules. Failures
invalidate the header and keep the journal for retry. Installation never selects
boot. Launch re-verifies the installed image and only then selects and restarts.
Tapping a verified installed firmware's Home card launches it directly, with a
short opening message and no recurring confirmation. Repeated taps dispatch
once. Busy, pending or unavailable images are blocked; shutdown refusal and
asynchronous validation/boot-selection failures show an error on Home. Settings
retains firmware management and install/update confirmations.

The worker stops network transfer, refuses an app or USB ownership/queued handoff,
keeps awake, and blocks new app/transfer starts until it finishes. It does no LVGL
work. The UI polls status and redraws only when it changes.
Progress reports one monotonic overall percentage, using weighted stages for
source validation, saved copy, erase, write, readback and final journal commit.
It measures work, not elapsed time; skipped verified work advances its budget.
Only success reaches 100%; failures keep their error and retry state. Stage byte
counters remain available in status/logs. Settings keeps its widgets in place
and coalesces bar/status updates to three seconds using fast refresh; full-page
rebuilds are reserved for screen transitions and completion/errors. Flash reads, writes,
erases, journal commits and boot verification share the HAL panel exclusion
mutex so cache-disabled operations cannot overlap e-ink streaming.
CrossPoint's Home card uses the same brand artwork as the packaged app, bundled
in the shell so it works without that app installed. The label is just its name.
Before queuing it, the idle shell uses `mos_runtime_prepare_shutdown()` to refuse
retained app workers and close/unload a stopped app only after they drain. SD
maintenance also works with USB MSC compiled out.

## Host updates and recovery

1. Verify the saved reader before overwriting it; a missing/damaged cache blocks
   the update. Verify the incoming mOS marker/image and record its hash and origin.
2. Write the new mOS into the peer slot; verify, select and restart. Preserve the
   old host. Failed writes/selection leave the update pending for retry.
3. At `shell ready`, pin/accept the current mOS before restoration. A pending host
   update is restored only if running in the new slot **and** its hash matches the
   journal. Rebooting the old host never restores over the new host candidate.
4. Reinstall the saved reader into the old host slot; clear pending only after
   full verification. Missing SD, write failures or failed journal commits keep
   pending and offer retry. With no installed reader, simply finish the journal.

Bootloader app rollback and anti-rollback are currently rejected by CMake for
this profile. The shared bootloader must retain last-selected-app behavior.
Successful shell startup is the current software acceptance boundary; hardware
display correctness and the shared bootloader are separate release gates.

Removal invalidates the other firmware's header and clears its journal. It keeps
the saved image and every data folder. Data deletion, per-fork `/.crosspoint`
folder swapping, a store, and unmodified-image mode
are not implemented. USB can copy sources onto SD, but installs occur only after
USB is stopped and the device owns the card.

## Verification on Linux

```sh
bash os/components/firmware/host_test/run.sh
bash tools/firmware/check_host.sh --regression
BUILD_DIR=/tmp/mos-firmware-preview/build OUT_DIR=/tmp/mos-firmware-preview/out \
  bash os/components/shell/preview/harness/build.sh
bash sim/run.sh
python3 tools/firmware/plan_host_migration.py os/build/firmware-host
```

The fault suite compiles the real worker and journal against fake flash/NVS/OTA.
It covers bad checksum/chip/device/old magic/path, failed journal commits and
body/header/erase/IDF verification failures, persisted retry, missing saved copy,
failed boot selection and acceptance, rebooting the old host, slot swap, no-reader
updates, launch, removal with saved copy retained, and layout rejection. The UI
harness covers confirmation/cancel, busy actions, update/retry/removal and cards.
The release image is additionally parsed by the exact device image validator.

The migration manifest validates the binary partition table and all artifact
offsets/hashes, including relocated fonts. It never flashes. See
`tools/firmware/README.md` for the pinned CrossPoint port and migration gates.

## Initial reader candidate (2026-12-15; superseded by port 6)

CrossPoint `ea534874`, FreeInk `99901125`, EPDiy `edc78157`, all UI languages,
plus the checked mOS return/update/NVS hooks: **5,752,048 bytes**, leaving only
**15,120 bytes** in a 5.5 MiB slot. It passes this component's real source validator.
Human tag: `2.0.0+ea534874`; Arduino's descriptor build version is `8343d0a`.
Its ELF contains the switch marker, return hook and NVS erase wrapper.

- Reader SHA256: `a3b4f0d827c4dcdcb7bb7e01cf3438e02428878ae1580aa61de5aa52d3a62262`
- Reader bootloader SHA256: `d8ae7e2c29383e93f4abaccd3e3b441634d1cd24e3a442e03a713d6d87f66178`
- Reader SDK: `v6.1-803-g94639ab7251`; mOS SDK: `v6.1-dirty`.

This closes the current image-size gate, with very little growth margin. It
does not establish shared-bootloader LCD timing, real SD/NVS behavior or safe
physical migration. The migration and mOS boot passed on 2026-12-16. the maintainer
confirmed CrossPoint installation and boot, but could not find the return entry;
its discoverability remains a hardware acceptance blocker. mOS was recovered
through otadata without replacing the reader or its SD files.
