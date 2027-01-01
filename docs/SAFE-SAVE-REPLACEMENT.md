# Safe shared save replacement and recovery (P1-08)

_2026-12-16. Runtime-owned storage contract; ABI stays 2 with no new field,
capability bit or exported symbol. This document is normative for the
permission-checked `file_rename` wrapper and the recovery helpers._

## Observed problem

ESP-IDF FatFS VFS `rename()` calls `f_rename` and **cannot replace an existing
destination**; POSIX host `rename()` normally does. An app that writes a
complete sibling temp and calls `file_rename(temp, target)` therefore failed
when `target` existed, and legacy app fallbacks that unlinked the live target
after a failed rename lost the previous complete save. `file_rename` must
never unlink a live destination to force a rename, and a POSIX host success
must not be treated as FAT acceptance.

## Contract for callers

- Keep the existing save flow: write a complete sibling temp (for example
  `.note.tmp` or `note.tmp`), check all writes, close it, then call
  `file_rename(temp, target)` and check the result.
- Never unlink, truncate or rewrite the live target merely to make rename
  succeed. Never remove the previous save on failure.
- On rename failure keep the temp and report the error; a complete target or a
  complete recoverable backup/journal remains. Temp names and reserved
  `.mosrep.*` names must not be user data.
- Serialize your own writers per logical save where practical; the runtime also
  serializes every replacement/recovery internally.

No new ABI field is required, so old apps and old hosts stay compatible.
Callers cannot detect FAT overwrite differences; all existing-destination
regular-file replacement goes through this wrapper.

## Paths and permissions

The existing wrapper still resolves both ends with the same `target_path`
rules and write-checks both ends: app-relative, `user/...` needs `user-write`,
`sd/...` is read-only and denied for rename, traversal/absolute/`\\`/`:`/`*?\"<>|`
and empty segments reject, and resolved strings are re-checked inside their
root. Host builds additionally `lstat` every component below the root and
reject symlink components; device FAT has no symlinks. Recovery journal paths
must resolve under the SD root with valid relative segments and no host
symlink escape.

## Reserved artifacts and ownership

All paths are relative to the SD root.

- Journal slots: `metalio/e-ink/.mosrep.journal.0` .. `.mosrep.journal.3`
  (four fixed bounded slots; no directory scan at boot).
- Sibling backup: in the target's directory,
  `.mosrep.<target-basename>.backup`.

Rules:

- A journal is **owned** only if it is exactly the fixed serialized size
  (820 bytes) and validates: magic `MOSREPJ1`, version 1, size, CRC-32 over the
  token..paths bytes, state `PREPARED`, NUL-terminated SD-contained target and
  source paths, target != source, neither path a journal slot.
- A backup is considered owned only while a valid journal references its
  derived target. A valid journal is created **before** the target moves, so
  the backup name cannot be pre-existing during that operation.
- Pre-existing or malformed files with reserved names are never overwritten,
  claimed, treated as journals or deleted. Replacement returns `MOS_ERR_IO` on
  a reserved backup-name collision or when all four journal slots are occupied
  by foreign/invalid files; a malformed slot is skipped and the next free slot
  is used. Recovery ignores invalid slots without deleting them.
- Valid owned journal/backup artifacts are hidden from `dir_list` and refused
  by app `file_open`, `file_truncate`, `file_remove` and `file_rename`
  (`MOS_ERR_BUSY` / NULL). Foreign files with the same names remain visible and
  accessible until the user removes them.

## Replacement protocol (existing destination, both regular files)

Serialized by one runtime mutex. No app callbacks run while it is held.

1. Recover any pending valid journal slots (bounded 4) or return `MOS_ERR_IO`.
   Destination absent keeps the legacy plain rename for files and directories.
   If either end is a directory while the destination exists, return
   `MOS_ERR_UNSUPPORTED` and change nothing (explicitly no directory replace).
2. Validate source and old target are regular files; reject backup-name
   collision; choose the first free journal slot.
3. Compute source size/CRC-32 and old-target size/CRC-32 with a fixed 1 KiB
   buffer. Any read failure returns `MOS_ERR_IO` with target/source untouched.
4. Create the chosen slot with `O_WRONLY|O_CREAT|O_EXCL`. Write the complete
   journal **once**, check the returned count for short writes, check `fsync`
   and `close`, then close. Any failure unlinks the new slot (best effort) and
   returns `MOS_ERR_IO` before any target mutation.
5. `rename(target, backup)`: moves the live old target to the owned sibling
   backup atomically (destination absent on both FAT and POSIX). Failure leaves
   the old target in place and cleans the journal.
6. Read back and validate the backup against the journaled old size/CRC. On
   failure restore `rename(backup, target)`; if restore succeeds remove the
   journal; if restore fails retain backup + journal, target stays missing, and
   return `MOS_ERR_IO`.
7. Publish `rename(source, target)` (target now absent). On failure restore
   `rename(backup, target)`: if successful old target is back and source temp
   is still present; if restore fails retain backup + journal, target stays
   missing, source temp stays present, return `MOS_ERR_IO`.
8. On successful publish, unlink backup then journal. Cleanup failure does not
   hide a successful publish: return `MOS_OK`, keep the remaining artifact
   owned/hidden, log a warning, and let the next recovery pass clean it.

Source/temp/backup retention:

- Failure before publish moves/renames the source temp: source is retained; old
  target is in place or restored.
- Publish rename failure: source temp is retained; old target is restored or
  backup + journal are retained when restore fails.
- Publish success: source has moved to target (its old path no longer exists).
  Backup/journal are removed; if cleanup fails they stay owned/hidden for
  recovery.
- The runtime never deletes the app's source temp or any foreign file.

## Recovery protocol and crash windows

Recovery is one bounded pass over the four fixed journal slots. It runs at
`mos_abi_bind_app()` before an app runs and lazily before storage access while
recovery is pending. It never scans directories. Pending means a previous
recovery could not finish; wrappers retry it before file/listing access and
return IO if it still fails. A failed restore blocks storage access rather than
letting an app believe the target is intact.

For each valid journal (under the lock):

- **Target exists, backup absent**: target matches journaled old or source
  (new) size+CRC -> remove journal; otherwise retain journal and report IO
  (conflict).
- **Target exists, backup exists**: validate backup against journaled old
  size+CRC. If valid, remove backup then journal. If not valid, never delete
  the backup; remove our journal and log mismatch. If target matches neither
  old nor new, retain journal+backup and report IO.
- **Target missing, backup exists**: validate backup against journaled old
  size+CRC. If valid, `rename(backup, target)` restores the previous complete
  file, then remove journal. If validation fails or restore rename fails,
  retain backup+journal (recoverable data not deleted) and report IO; never
  claim the original target is intact when it moved.
- **Target missing, backup missing**: retain journal, log, report IO; nothing
  can be restored automatically.

Crash windows covered:

| Crash point | On next recovery/access |
|---|---|
| During journal write/fsync/close (before target move) | slot is invalid/foreign and skipped; target old and source intact. Live write failure cleans its slot best effort; a crash partial slot is left untouched and future ops use other slots |
| After journal complete, before target->backup rename | target old matches, backup absent -> journal removed; target/source intact |
| After target->backup rename, before validation/publish | target missing, backup valid -> backup restored to target; source temp retained |
| After source->target publish, before cleanup | target matches source (new) -> backup/journal cleaned; new complete target kept |
| During cleanup (after backup unlink) | target matches source, backup absent -> journal removed |
| Failed restore (target missing, backup retained) | retained complete backup + journal; IO reported; retry/boot restores; source temp also retained |
| Corrupt/mismatched backup | retained with journal, IO reported; never deleted blindly |
| All slots foreign/full or reserved backup collision | explicit `MOS_ERR_IO`; target/source and foreign files unchanged |

## Failure, concurrency and card-removal behavior

- One runtime mutex serializes all replacements and recovery attempts. Same
  target and different targets are deterministic; the lock is never held across
  app callbacks, and boot recovery is bounded to four fixed slots (not a
  directory scan). Work per operation is O(source+target size) with fixed
  stack/buffer use.
- **Fixed scratch workspace for constrained stacks (P1-08 correction):** all
  large buffers (loaded/prepared journal, serialized journal bytes, 1 KiB
  streaming CRC/read buffer, target/slot/backup paths) live in one bounded
  BSS workspace (`s_ws`, `mos_storage_replace.c`, 3860-byte payload /
  ~3864 bytes with struct padding on rv32/host),
  not on task stacks. It is zero-initialized in `mos_storage_replace_init()`
  and every access is made while holding the single replacement/recovery
  mutex; nested locked helpers use distinct workspace fields (journal vs
  journal bytes vs I/O buffer vs outer target/slot/backup paths) so they cannot
  alias a journal still in use. Helpers called before taking the mutex
  (`sr_reserved_slot_path`, `sr_sd_relative_valid`, `sr_slot_path`,
  `sr_backup_path_for`, `sr_parse_backup_path`) touch no shared workspace.
  Public artifact/recovery helpers take the mutex themselves before touching
  the workspace. The emulator-only diagnostic uses separate 2048-byte static
  fixture arrays, compiled out of release builds, so its setup never aliases
  the workspace used by replacement/recovery. No large local arrays remain in
  the production replacement/recovery call chain.
- Card removal / I/O errors surface as `MOS_ERR_IO`; if the journal was
  fsynced before mutation, the next mount/reboot recovery finds a valid slot
  and replays the table above. If removal occurs during journal creation,
  target was never mutated and the slot is absent/invalid/foreign and skipped.
- Multi-writer inside the firmware is serialized. An external PC writer is not
  serialized; CRC checks catch a target/backup that no longer matches the
  journal and retain it + report IO instead of overwriting.

## Durability limits (exact)

- The journal is written once and `fsync`/`close` errors are checked before
  any target mutation. If `fsync` fails the replacement aborts with target and
  source untouched.
- FAT/FatFS does **not** provide a transactional power-loss guarantee or atomic
  directory/metadata journal. A successful return guarantees that, absent card
  corruption or an external interfering writer, `target` contains the complete
  new bytes and the source moved; it does **not** promise full transactional
  atomicity across sudden power loss. On failure, the previous complete bytes
  are guaranteed to exist either in place at `target` or in the explicit
  retained sibling backup + journal. If restoring the backup itself fails,
  `target` may be absent until recovery succeeds; the runtime returns
  `MOS_ERR_IO` and callers/docs must not claim the target is intact while it
  moved. After sudden loss the card may present old, new, missing, or sibling
  states; a surviving valid journal/backup is recovered deterministically as
  above.
- Card/FAT corruption, controller reordering not covered by `f_sync`, or
  removal of both target and backup cannot be solved by this protocol.
  Existing open-handle tracking/cleanup is unchanged; open handles to the old
  target refer to the moved/old file as the OS permits.

## Tests and emulator diagnostic

Host regression (`bash os/components/runtime/host_test/run.sh`)
includes `host_test/test_storage_replace.c` using real files plus a FAT-like
no-overwrite `rename` wrapper in `test_main.c`: normal existing-destination
replacement and bytes, new file/directory renames, existing-directory
explicit failure, missing source/target, reserved-name collisions, malformed
journal/slots, every hookable protocol step failure (source/target read,
journal open/write/short-write/fsync/close, backup rename/validate, publish,
restore, cleanup unlink), restart recovery replay, failed restore retention
and retry, permissions/traversal/symlink escape, protected/hidden artifacts,
foreign reserved file visibility, and pthread concurrent same/different target
writers.

Bounded fresh-SD emulator diagnostic uses the real FAT wrapper paths and is
compiled only for an optional diagnostic build (absent from release):

```sh
# configure/build with the runtime component flag enabled (on Linux)
export MOS_STORAGE_REPLACE_EMU_DIAG=1
cd os && idf.py -B build/p108diag -DIDF_TARGET=esp32s31 build
# fresh SD image in emulator; expect the diagnostic marker
tools/emu/run.sh --build-dir p108diag --reset-sd \
  --expect "operation=storage_replace stage=emu_diag result=PASS"
# release boot check (no flag): expect default "shell ready"
tools/emu/run.sh --build-dir p108release
```

The diagnostic creates a tiny reserved diagnostic file set under
`user/.p108diag`, performs an existing-destination replacement on FAT, injects
a publish+restore failure leaving a recoverable sibling, replays recovery to
the previous complete bytes, verifies all artifacts/cleanup, removes its own
files and logs `stage=emu_diag result=PASS|FAIL`. It is bounded to those files
and does not touch user content; it releases the runtime mutex before any app
callback (none) and does not run in release builds.

## Files

- `os/interfaces/mos_storage_replace.h` — public native contract/comments.
- `os/components/runtime/mos_storage_replace.{c,h}` — protocol, recovery,
  hooks (test/diagnostic builds only), locks.
- `os/components/runtime/mos_abi.c` — rename wrapper, recovery-before-access,
  artifact protection/hiding, init/bind/emulator diagnostic hook.
- `os/components/runtime/mos_paths.c`, `mos_rt.h` — host symlink containment.
- `os/components/runtime/CMakeLists.txt` — source + opt-in diagnostic define.
- `os/components/runtime/host_test/{run.sh,test_main.c,test_storage_replace.c}`.
- `sdk/include/mos_api.h` comment, `sdk/abi_symbols.txt`, `sdk/README.md`.
- `sdk/host/mock_host.h`, `sim/sim_api.c`, `sdk/samples/storage_replace/*`,
  `sim/scripts/storage_replace.script`.
