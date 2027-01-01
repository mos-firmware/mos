# Shared user area (`metalio/e-ink/user/`)

_2026-12-14. Runtime-owned. The area is a normal folder tree on the SD card, so
other permitted apps and a PC (over USB MSC) read the same files. It is not app
data and it is not the read-only `metalio/e-ink/shared/` library._

## Layout

```
metalio/e-ink/
  apps/<id>/data/     app-private, unchanged
  shared/             read-only library (books, fonts), unchanged
  user/               shared user area: vaults, documents, exports
    vault/note.md
```

`mos_runtime_init()` creates `metalio/e-ink/user/` next to the apps and shared
roots. The folder is ordinary FAT: whatever an app writes with `user/...` is
what the PC sees, and vice versa.

## Path semantics (ABI unchanged, still 2)

Paths are still relative and app-supplied. Only the prefix changes the root:

| app path | resolves to |
|---|---|
| `notes.txt` | `<app data>/notes.txt` (unchanged) |
| `user` | `metalio/e-ink/user` (directory calls only) |
| `user/vault/note.md` | `metalio/e-ink/user/vault/note.md` |
| `sd` | the SD card root (directory calls only, needs `sd-read`) |
| `sd/Books/a.epub` | `<card root>/Books/a.epub` (read-only, needs `sd-read`) |
| `users/x`, `userdata/x`, `vault/user/x` | app-relative (the prefix is exactly `user/`) |
| `sdcard/x`, `sdx/x`, `Books/sd/x` | app-relative (the prefix is exactly `sd/`) |
| `shared/...` via `shared_read*` | read-only library (unchanged) |

`dir_list` accepts `"user"` for the area root and `"user/vault"` for a
subdirectory; both return the usual JSON array of
`{"name","type":"file"|"dir","size"}`. The same applies to `"sd"` and
`"sd/..."` for the whole card.

Safety (same checks as app paths, plus a root re-check):

- rejects `..`, `.`, absolute paths, backslashes, `:`, `*?\"<>|`, control bytes,
  empty segments (`user//x`, `user/`) and paths longer than 200 relative bytes;
- the resolved path must still start with the user root, so no crafted path can
  escape it. ESP32 VFS has no symlinks; the check is defence in depth.

## Permissions

Manifest permissions, validated by the runtime and `tools/mospkg`:

| manifest string | bit | allows |
|---|---|---|
| `user-read` | `MOS_PERM_USER_READ` (`1 << 8`) | `file_open` read-only, `file_read`, `dir_list`, `file_size`/`file_seek` on the handle |
| `user-write` | `MOS_PERM_USER_WRITE` (`1 << 9`) | `file_open` create/write/append/truncate, `file_write`, `file_truncate`, `file_rename`, `file_remove`, `dir_create`, and reads (write implies read) |
| `sd-read` | `MOS_PERM_SD_READ` (`1 << 10`) | read-only whole-card access through `sd` / `sd/...`: `file_open` read-only, `file_read`, `dir_list`, `file_size`/`file_seek`; every mutating call is denied |

### Whole-card read (`sd/`)

Apps such as the readers need to find books wherever the user uploaded them
(Transfer saves anywhere in the SD tree). `sd` lists the card root and
`sd/<path>` resolves read-only under it; the same relative-path safety rules
apply (`sd/..`, `sd//x`, `sd/` and over-long paths are rejected). `sd-read`
never grants writes — `file_open` create/write/truncate, `file_truncate`,
`file_rename`, `file_remove` and `dir_create` all return `MOS_ERR_DENIED` even
with the permission. `sd` and `sd/...` are reserved; apps without `sd-read` get
`MOS_ERR_DENIED`, and app-relative paths like `sdcard/x` or `sdx/x` are
untouched.

- Apps without either permission are unchanged: app paths work as today, and
  any `user/...` call returns `MOS_ERR_DENIED` (or `NULL` from `file_open`)
  with `operation=<op> stage=permission result=denied` in the log.
- An app with only `user-read` can list and read, but every mutating call fails
  with `MOS_ERR_DENIED` even when the path is otherwise valid. `file_write` on a
  handle is re-checked for the same reason.
- `file_rename` write-checks both ends: moving out of or into the area needs
  `user-write`; app-to-app renames stay permission-free.
- `shared_read`/`shared_read_at` and the app data folder are untouched.

Manifest example:

```json
{
  "id": "notes",
  "name": "Notes",
  "version": "1.0.0",
  "abiVersion": 2,
  "entry": "notes.elf",
  "permissions": ["user-read", "user-write"]
}
```

An app that should only display the vault declares `["user-read"]`; one that
imports/exports declares `["user-write"]` (or both, for clarity in the
installer UI).

## Save replacement and crash recovery (P1-08)

`file_open`/`file_write`/`file_rename` stay ABI 2, but `file_rename` now makes
existing regular-file replacement safe on FAT (where `f_rename` rejects an
existing destination):

- App contract unchanged: write a complete sibling temp, close it, call
  `file_rename(temp, target)`. Never delete `target` to force a rename.
- Destination absent: plain rename (file or directory) as before.
- Existing destination and both regular files: the runtime creates a validated
  journal in bounded fixed slots `<sd>/metalio/e-ink/.mosrep.journal.0..3`,
  `fsync`s/checks it, moves the old target to sibling
  `<dir>/.mosrep.<name>.backup`, validates it, renames the source onto target,
  then removes backup and journal. Any failure before publish restores the old
  file; a failed restore keeps the complete backup + journal and returns
  `MOS_ERR_IO`.
- Existing directory destination: `MOS_ERR_UNSUPPORTED` (no directory
  replacement; both trees unchanged).
- Recovery: `mos_storage_replace_recover_all()` scans only the 4 fixed slots at
  app bind and before storage access when pending; no directory-wide boot scan.
  Target missing -> validated backup restored; target old/new -> artifacts
  cleaned; conflict/invalid backup -> retained and IO reported, never claimed
  intact and never deleted blindly.
- Reserved names are never taken from pre-existing foreign files: invalid or
  foreign `.mosrep.*` files are left visible/untouched and collisions fail
  explicitly. Valid owned journal/backup artifacts are hidden from `dir_list`
  and refused by app open/remove/rename.

Exact protocol, failure/collision rules and FAT durability limits are in
`docs/SAFE-SAVE-REPLACEMENT.md`; regression tests are in
`os/components/runtime/host_test/test_storage_replace.c`.

## Compatibility

- ABI stays 2; permissions are manifest data, so no struct changes.
- Apps without either permission behave exactly as before for app-relative
  paths; only the reserved names `user` (directory calls) and `user/...` return
  `MOS_ERR_DENIED`.
- `user` and `user/...` are now reserved: an app that happened to create a
  literal file or folder named `user` in its own data folder must rename it.
- `shared/` and `metalio/e-ink/shared/` are untouched.
