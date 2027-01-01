#pragma once
/* Safe shared save replacement and recovery (P1-08).
 *
 * Runtime-owned native contract. The app ABI is unchanged: apps keep writing
 * a complete sibling temp and calling api->file_rename(temp, target). The
 * permission-checked rename wrapper routes existing-destination regular-file
 * replacement through this module.
 *
 * Filesystem assumptions: a POSIX host rename normally overwrites an existing
 * destination, while the ESP-IDF FatFS VFS rename (f_rename) rejects an
 * existing destination. This module works with either backend:
 *  - destination absent: a plain rename is used (file or directory);
 *  - destination present and either side is a directory: explicit
 *    MOS_ERR_UNSUPPORTED (no directory replacement);
 *  - both regular files: the old destination is moved to an owned sibling
 *    backup only after a validated journal is durably created, the new source
 *    is renamed onto the target, and the backup is removed. Failures restore
 *    the backup in place; if that restore itself fails, the target may be
 *    absent until recovery while the previous complete bytes remain in the
 *    retained owned sibling backup + journal, and MOS_ERR_IO is returned.
 *    Callers must never claim the target is intact when it moved.
 *
 * The journal lives in bounded fixed slots under <sd>/metalio/e-ink/
 * (.mosrep.journal.0..3), so boot recovery does not scan directories. The
 * sibling backup is .mosrep.<name>.backup next to the target. Neither an
 * arbitrary pre-existing file with a reserved name nor a malformed journal is
 * treated as owned or deleted. Valid owned artifacts are hidden from app
 * listings and protected from app modification.
 *
 * Durability limits: journal fsync is checked before any mutation and every
 * step error is reported, but FAT has no atomic directory/metadata journal.
 * A successful return guarantees the target holds the complete new source file.
 * On failure the previous complete file remains at the target or in a retained
 * owned backup; a failed restore can leave the target absent until recovery.
 * These guarantees are subject to card/FAT integrity;
 * it does NOT promise transactional power-loss atomicity. After sudden power
 * loss a reboot/mount may present old, new, missing or sibling states; a
 * valid journal/backup is recovered deterministically before storage access.
 * FAT/card corruption or an external writer removing both target and backup
 * cannot be repaired.
 */
#include <stdbool.h>
#include <stdint.h>

#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Replace `destination` with `source` (both full paths under the SD root).
 * Returns MOS_OK, MOS_ERR_INVALID, MOS_ERR_UNSUPPORTED or MOS_ERR_IO.
 * Never deletes the live destination before a validated journal exists and
 * never unlinks a live destination merely to make rename succeed.
 * Serialized internally; safe to call from app tasks.
 */
mos_result_t mos_storage_replace_file(const char* source, const char* destination);

/* Boot/replay recovery for the bounded fixed journal slots. Returns MOS_OK if
 * no owned pending journal remains (or none existed), MOS_ERR_IO if a journal
 * could not be recovered/cleaned (retained for a later retry). Does not scan
 * directories. Called at app bind and before replacement/access.
 */
mos_result_t mos_storage_replace_recover_all(void);

/* True while a previous recovery step failed and remains pending (wrappers
 * call mos_storage_replace_recover_all() before access). Initially true until
 * the first recovery scan completes. */
bool mos_storage_replace_recovery_pending(void);

/* True when `full_path` is a valid owned journal slot or a sibling backup
 * referenced by a valid owned journal. Invalid/foreign files with the same
 * reserved names return false and are never claimed or removed. */
bool mos_storage_replace_artifact_protected(const char* full_path);
bool mos_storage_replace_artifact_hidden(const char* full_path);

#ifdef __cplusplus
}
#endif
