/* Safe shared save replacement and recovery (P1-08).
 *
 * Protocol (existing destination regular file, source regular file):
 *   1. Serialize under one runtime lock (per operation, no app callbacks).
 *   2. Recover any valid pending journal slot first (bounded 4 fixed slots).
 *   3. Reject reserved-name collisions without touching foreign files.
 *   4. Compute source and old-target size + CRC-32 (bounded 1 KiB buffer).
 *   5. Create a journal in the first free fixed slot with O_CREAT|O_EXCL,
 *      write it once, fsync and close with error checks.
 *   6. Rename target -> sibling .mosrep.<name>.backup (target now absent).
 *   7. Validate the moved backup against the journaled old size/CRC.
 *   8. Rename source -> target (publish).
 *   9. Unlink backup then journal (best effort; leftovers stay owned/hidden
 *      and are cleaned by the next recovery pass). On any failure after the
 *      move, restore backup -> target; if restore fails, retain backup +
 *      journal and report IO so the next boot/access restores it.
 *
 * Crash windows are recoverable because the journal is complete and fsynced
 * before the target is moved. A journal is owned only when its magic, size,
 * version, CRC, paths and target/source fields validate. Invalid/foreign
 * files with reserved names are never deleted or treated as ours.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mos_rt.h"
#include "mos_storage_replace.h"

#ifdef MOS_RT_HOST
#include <pthread.h>
#else
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#endif

#define SR_JOURNAL_MAGIC "MOSREPJ1"
#define SR_JOURNAL_MAGIC_LEN 8
#define SR_JOURNAL_VERSION 1u
#define SR_JOURNAL_STATE_PREPARED 1u
#define SR_JOURNAL_SLOTS 4
#define SR_JOURNAL_PATH_MAX 384
#define SR_BACKUP_PATH_MAX 448
#define SR_IO_CHUNK 1024u

/* Serialized journal layout (little-endian fields, fixed-size path arrays):
 *   0..7   magic "MOSREPJ1"
 *   8..11  version
 *   12..15 total size (820)
 *   16..19 CRC-32 of bytes 20..819
 *   20..23 token
 *   24..27 state
 *   28..35 target size (u64)
 *   36..43 source size (u64)
 *   44..47 target CRC
 *   48..51 source CRC
 *   52..435 target path[384]
 *   436..819 source path[384]
 */
#define SR_OFF_MAGIC 0
#define SR_OFF_VERSION 8
#define SR_OFF_SIZE 12
#define SR_OFF_CRC 16
#define SR_OFF_TOKEN 20
#define SR_OFF_STATE 24
#define SR_OFF_TARGET_SIZE 28
#define SR_OFF_SOURCE_SIZE 36
#define SR_OFF_TARGET_CRC 44
#define SR_OFF_SOURCE_CRC 48
#define SR_OFF_TARGET_PATH 52
#define SR_OFF_SOURCE_PATH (SR_OFF_TARGET_PATH + SR_JOURNAL_PATH_MAX)
#define SR_JOURNAL_SIZE (SR_OFF_SOURCE_PATH + SR_JOURNAL_PATH_MAX)

typedef struct {
    uint32_t token;
    uint32_t state;
    uint64_t target_size;
    uint64_t source_size;
    uint32_t target_crc;
    uint32_t source_crc;
    char target[SR_JOURNAL_PATH_MAX];
    char source[SR_JOURNAL_PATH_MAX];
} sr_journal_t;

/* Bounded, zero-initialized scratch workspace. All large buffers live here
 * instead of on task stacks. Every access is made while holding the single
 * replacement/recovery mutex (except emulator-only diag fixtures, which use
 * their own static arrays below). Nested locked helpers use distinct fields:
 *   - journal/journal_bytes: at most one loaded or prepared journal at a time
 *   - io_buf:      one streaming CRC/read buffer (never nested)
 *   - target/slot: outer target path and journal-slot path are distinct so
 *                  parsing/ownership checks cannot alias the journal strings
 *   - backup:      sibling backup path (distinct from slot)
 */
typedef struct {
    sr_journal_t journal;
    uint8_t journal_bytes[SR_JOURNAL_SIZE];
    uint8_t io_buf[SR_IO_CHUNK];
    char target[SR_JOURNAL_PATH_MAX];
    char slot[SR_JOURNAL_PATH_MAX];
    char backup[SR_BACKUP_PATH_MAX];
} sr_workspace_t;

static sr_workspace_t s_ws;

static bool s_pending = true;
static uint32_t s_token_counter;

#if defined(MOS_RT_HOST) || defined(MOS_STORAGE_REPLACE_TEST_HOOKS)
static const mos_storage_replace_test_hook_t* s_test_hook;

void mos_storage_replace_set_test_hook(const mos_storage_replace_test_hook_t* hook) {
    s_test_hook = hook;
}

static bool sr_fail(const char* step, const char* path) {
    if (s_test_hook != NULL && s_test_hook->inject != NULL &&
        s_test_hook->inject(s_test_hook->ctx, step, path) != 0) {
        return true;
    }
    return false;
}

static int sr_write_limit(void) {
    return s_test_hook != NULL ? s_test_hook->journal_write_limit : 0;
}
#else
static bool sr_fail(const char* step, const char* path) {
    (void)step;
    (void)path;
    return false;
}
static int sr_write_limit(void) { return 0; }
#endif

/* --------------------------------------------------------------- locking */

#ifdef MOS_RT_HOST
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
void mos_storage_replace_init(void) {
}
static bool sr_lock(void) { return pthread_mutex_lock(&s_lock) == 0; }
static void sr_unlock(void) { pthread_mutex_unlock(&s_lock); }
#else
static SemaphoreHandle_t s_lock;
void mos_storage_replace_init(void) {
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
}
/* Initialized before consumers by mos_abi_init. Never proceed unlocked when
 * allocation failed, and never race to create independent lazy mutexes. */
static bool sr_lock(void) {
    return s_lock != NULL && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE;
}
static void sr_unlock(void) {
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}
#endif

/* ----------------------------------------------------------- small utils */

static uint32_t sr_crc_update(uint32_t crc, const uint8_t* data, size_t len) {
    static const uint32_t k_nibble[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        crc = (crc >> 4) ^ k_nibble[crc & 0xFu];
        crc = (crc >> 4) ^ k_nibble[crc & 0xFu];
    }
    return crc;
}

static uint32_t sr_crc32(const uint8_t* data, size_t len) {
    return sr_crc_update(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
}

static void sr_put32(uint8_t* out, uint32_t value) {
    out[0] = (uint8_t)(value & 0xFFu);
    out[1] = (uint8_t)((value >> 8) & 0xFFu);
    out[2] = (uint8_t)((value >> 16) & 0xFFu);
    out[3] = (uint8_t)((value >> 24) & 0xFFu);
}

static void sr_put64(uint8_t* out, uint64_t value) {
    sr_put32(out, (uint32_t)(value & 0xFFFFFFFFu));
    sr_put32(out + 4, (uint32_t)(value >> 32));
}

static uint32_t sr_get32(const uint8_t* in) {
    return (uint32_t)in[0] | ((uint32_t)in[1] << 8) | ((uint32_t)in[2] << 16) |
           ((uint32_t)in[3] << 24);
}

static uint64_t sr_get64(const uint8_t* in) {
    return (uint64_t)sr_get32(in) | ((uint64_t)sr_get32(in + 4) << 32);
}

static int sr_stat_path(const char* path, struct stat* st) {
#ifdef MOS_RT_HOST
    return lstat(path, st);
#else
    /* ESP VFS exposes stat only; there are no symlinks on FAT. */
    return stat(path, st);
#endif
}


static bool sr_sd_relative_valid(const char* path) {
    const char* root = mos_rt_sd_root();
    if (root == NULL || root[0] == '\0' || path == NULL || path[0] == '\0') {
        return false;
    }
    size_t root_len = strlen(root);
    while (root_len > 1 && root[root_len - 1] == '/') {
        --root_len;
    }
    if (strncmp(path, root, root_len) != 0) {
        return false;
    }
    const char* rest = path + root_len;
    if (rest[0] != '/' || rest[1] == '\0') {
        return false;
    }
    ++rest;
    if (!mos_path_valid_rel(rest)) {
        return false;
    }
    return mos_path_contained_host(root, path);
}

static bool sr_slot_path(int index, char* out, size_t cap) {
    const char* root = mos_rt_sd_root();
    if (root == NULL || root[0] == '\0') {
        return false;
    }
    int n = snprintf(out, cap, "%s/metalio/e-ink/.mosrep.journal.%d", root, index);
    return n > 0 && (size_t)n < cap;
}

static bool sr_backup_path_for(const char* target, char* out, size_t cap) {
    if (target == NULL) {
        return false;
    }
    const char* slash = strrchr(target, '/');
    if (slash == NULL || slash == target) {
        return false;
    }
    const char* base = slash + 1;
    if (base[0] == '\0') {
        return false;
    }
    int n = snprintf(out, cap, "%.*s/.mosrep.%s.backup", (int)(slash - target),
                     target, base);
    return n > 0 && (size_t)n < cap;
}

static bool sr_parse_backup_path(const char* full, char* target_out, size_t cap) {
    if (full == NULL || target_out == NULL) {
        return false;
    }
    const char* slash = strrchr(full, '/');
    if (slash == NULL || slash == full) {
        return false;
    }
    const char* base = slash + 1;
    static const char k_prefix[] = ".mosrep.";
    static const char k_suffix[] = ".backup";
    const size_t plen = sizeof(k_prefix) - 1;
    const size_t slen = sizeof(k_suffix) - 1;
    size_t blen = strlen(base);
    if (blen <= plen + slen || strncmp(base, k_prefix, plen) != 0 ||
        strcmp(base + blen - slen, k_suffix) != 0) {
        return false;
    }
    size_t mid = blen - plen - slen;
    if (mid == 0 || mid >= SR_JOURNAL_PATH_MAX) {
        return false;
    }
    if (strlen(full) >= SR_BACKUP_PATH_MAX) {
        return false;
    }
    int n = snprintf(target_out, cap, "%.*s/%.*s", (int)(slash - full), full,
                     (int)mid, base + plen);
    return n > 0 && (size_t)n < cap;
}

static bool sr_reserved_slot_path(const char* path) {
    const char* root = mos_rt_sd_root();
    if (path == NULL || root == NULL || root[0] == '\0') {
        return false;
    }
    static const char k_suffix[] = "/metalio/e-ink/.mosrep.journal.";
    size_t root_len = strlen(root);
    if (strncmp(path, root, root_len) != 0) {
        return false;
    }
    const char* rest = path + root_len;
    const size_t slen = sizeof(k_suffix) - 1;
    if (strncmp(rest, k_suffix, slen) != 0) {
        return false;
    }
    const char* digit = rest + slen;
    return digit[0] >= '0' && digit[0] <= '3' && digit[1] == '\0';
}

/* ------------------------------------------------------------- journal */

static void sr_journal_encode(const sr_journal_t* j, uint8_t out[SR_JOURNAL_SIZE]) {
    memset(out, 0, SR_JOURNAL_SIZE);
    memcpy(out + SR_OFF_MAGIC, SR_JOURNAL_MAGIC, SR_JOURNAL_MAGIC_LEN);
    sr_put32(out + SR_OFF_VERSION, SR_JOURNAL_VERSION);
    sr_put32(out + SR_OFF_SIZE, (uint32_t)SR_JOURNAL_SIZE);
    sr_put32(out + SR_OFF_TOKEN, j->token);
    sr_put32(out + SR_OFF_STATE, j->state);
    sr_put64(out + SR_OFF_TARGET_SIZE, j->target_size);
    sr_put64(out + SR_OFF_SOURCE_SIZE, j->source_size);
    sr_put32(out + SR_OFF_TARGET_CRC, j->target_crc);
    sr_put32(out + SR_OFF_SOURCE_CRC, j->source_crc);
    memcpy(out + SR_OFF_TARGET_PATH, j->target, strlen(j->target) + 1);
    memcpy(out + SR_OFF_SOURCE_PATH, j->source, strlen(j->source) + 1);
    uint32_t crc = sr_crc32(out + SR_OFF_TOKEN, SR_JOURNAL_SIZE - SR_OFF_TOKEN);
    sr_put32(out + SR_OFF_CRC, crc);
}

static bool sr_path_field_valid(const uint8_t* field) {
    const void* nul = memchr(field, '\0', SR_JOURNAL_PATH_MAX);
    if (nul == NULL) {
        return false;
    }
    const char* path = (const char*)field;
    if (path[0] == '\0') {
        return false;
    }
    return sr_sd_relative_valid(path);
}

static bool sr_journal_decode(const uint8_t* in, size_t len, sr_journal_t* j) {
    if (in == NULL || j == NULL || len != SR_JOURNAL_SIZE) {
        return false;
    }
    if (memcmp(in + SR_OFF_MAGIC, SR_JOURNAL_MAGIC, SR_JOURNAL_MAGIC_LEN) != 0) {
        return false;
    }
    if (sr_get32(in + SR_OFF_VERSION) != SR_JOURNAL_VERSION ||
        sr_get32(in + SR_OFF_SIZE) != (uint32_t)SR_JOURNAL_SIZE) {
        return false;
    }
    uint32_t stored_crc = sr_get32(in + SR_OFF_CRC);
    uint32_t calc_crc =
        sr_crc32(in + SR_OFF_TOKEN, SR_JOURNAL_SIZE - SR_OFF_TOKEN);
    if (stored_crc != calc_crc) {
        return false;
    }
    memset(j, 0, sizeof(*j));
    j->token = sr_get32(in + SR_OFF_TOKEN);
    j->state = sr_get32(in + SR_OFF_STATE);
    j->target_size = sr_get64(in + SR_OFF_TARGET_SIZE);
    j->source_size = sr_get64(in + SR_OFF_SOURCE_SIZE);
    j->target_crc = sr_get32(in + SR_OFF_TARGET_CRC);
    j->source_crc = sr_get32(in + SR_OFF_SOURCE_CRC);
    if (j->state != SR_JOURNAL_STATE_PREPARED) {
        return false;
    }
    if (!sr_path_field_valid(in + SR_OFF_TARGET_PATH) ||
        !sr_path_field_valid(in + SR_OFF_SOURCE_PATH)) {
        return false;
    }
    memcpy(j->target, in + SR_OFF_TARGET_PATH, SR_JOURNAL_PATH_MAX);
    memcpy(j->source, in + SR_OFF_SOURCE_PATH, SR_JOURNAL_PATH_MAX);
    if (strcmp(j->target, j->source) == 0) {
        return false;
    }
    if (sr_reserved_slot_path(j->target) || sr_reserved_slot_path(j->source)) {
        return false;
    }
    return true;
}

/* 0 = valid journal, 1 = missing/foreign/invalid. Never creates or deletes. */
static int sr_load_journal(const char* slot_path, sr_journal_t* j) {
    struct stat st;
    if (sr_stat_path(slot_path, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size != (off_t)SR_JOURNAL_SIZE) {
        return 1;
    }
    int fd = open(slot_path, O_RDONLY);
    if (fd < 0) {
        return 1;
    }
    size_t got = 0;
    while (got < SR_JOURNAL_SIZE) {
        ssize_t n = read(fd, s_ws.journal_bytes + got, SR_JOURNAL_SIZE - got);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return 1;
        }
        if (n == 0) {
            break;
        }
        got += (size_t)n;
    }
    close(fd);
    if (got != SR_JOURNAL_SIZE) {
        return 1;
    }
    return sr_journal_decode(s_ws.journal_bytes, SR_JOURNAL_SIZE, j) ? 0 : 1;
}

static bool sr_any_valid_journal_for_target(const char* target) {
    for (int i = 0; i < SR_JOURNAL_SLOTS; ++i) {
        if (!sr_slot_path(i, s_ws.slot, sizeof(s_ws.slot))) {
            continue;
        }
        if (sr_load_journal(s_ws.slot, &s_ws.journal) == 0 &&
            strcmp(s_ws.journal.target, target) == 0) {
            return true;
        }
    }
    return false;
}

static bool sr_slot_valid(int index) {
    if (!sr_slot_path(index, s_ws.slot, sizeof(s_ws.slot))) {
        return false;
    }
    return sr_load_journal(s_ws.slot, &s_ws.journal) == 0;
}

/* -------------------------------------------------------------- file IO */

static int sr_file_crc(const char* path, const char* open_step,
                       const char* read_step, uint64_t* size_out,
                       uint32_t* crc_out) {
    if (sr_fail(open_step, path)) {
        errno = EIO;
        return -1;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    uint32_t crc = 0xFFFFFFFFu;
    uint64_t total = 0;
    for (;;) {
        if (sr_fail(read_step, path)) {
            close(fd);
            errno = EIO;
            return -1;
        }
        ssize_t n = read(fd, s_ws.io_buf, SR_IO_CHUNK);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        crc = sr_crc_update(crc, s_ws.io_buf, (size_t)n);
        total += (uint64_t)n;
    }
    if (close(fd) != 0) {
        return -1;
    }
    if (size_out != NULL) {
        *size_out = total;
    }
    if (crc_out != NULL) {
        *crc_out = crc ^ 0xFFFFFFFFu;
    }
    return 0;
}

/* Returns 0 match, 1 missing, 2 mismatch, -1 IO/error. */
static int sr_file_matches(const char* path, uint64_t expect_size,
                           uint32_t expect_crc, const char* open_step,
                           const char* read_step) {
    struct stat st;
    if (sr_stat_path(path, &st) != 0) {
        return errno == ENOENT ? 1 : -1;
    }
    if (!S_ISREG(st.st_mode)) {
        return -1;
    }
    uint64_t size = 0;
    uint32_t crc = 0;
    if (sr_file_crc(path, open_step, read_step, &size, &crc) != 0) {
        return -1;
    }
    return (size == expect_size && crc == expect_crc) ? 0 : 2;
}

static int sr_unlink_step(const char* path, const char* step) {
    if (sr_fail(step, path)) {
        errno = EIO;
        return -1;
    }
    if (unlink(path) != 0 && errno != ENOENT) {
        return -1;
    }
    return 0;
}

/* Unlink backup then journal. Ordering keeps the journal present if backup
 * cleanup fails so the backup stays owned/hidden and retryable. */
static int sr_cleanup_pair(const char* backup, const char* slot,
                           const char* target) {
    if (sr_unlink_step(backup, "cleanup_backup_unlink") != 0) {
        RT_LOGW("operation=storage_replace stage=cleanup result=backup_unlink_failed path=%s",
                target);
        return -1;
    }
    if (sr_unlink_step(slot, "cleanup_journal_unlink") != 0) {
        RT_LOGW("operation=storage_replace stage=cleanup result=journal_unlink_failed path=%s",
                target);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------- recovery */

/* Recover one validated journal while holding the lock. Never deletes a
 * backup unless it matches the journaled previous complete target bytes. */
static int sr_recover_journal(const sr_journal_t* j, const char* slot_path) {
    if (!sr_backup_path_for(j->target, s_ws.backup, sizeof(s_ws.backup))) {
        RT_LOGE("operation=storage_replace stage=recover result=bad_backup_path path=%s",
                j->target);
        return MOS_ERR_IO;
    }
    const char* backup = s_ws.backup;
    struct stat st;
    int tr = sr_stat_path(j->target, &st);
    bool t_exists = tr == 0;
    if (t_exists && !S_ISREG(st.st_mode)) {
        RT_LOGE("operation=storage_replace stage=recover result=target_not_regular path=%s",
                j->target);
        return MOS_ERR_IO;
    }
    if (tr != 0 && errno != ENOENT) {
        return MOS_ERR_IO;
    }
    int br = sr_stat_path(backup, &st);
    bool b_exists = br == 0;
    if (b_exists && !S_ISREG(st.st_mode)) {
        RT_LOGE("operation=storage_replace stage=recover result=backup_not_regular path=%s",
                j->target);
        return MOS_ERR_IO;
    }
    if (br != 0 && errno != ENOENT) {
        return MOS_ERR_IO;
    }

    if (t_exists) {
        int target_old = sr_file_matches(j->target, j->target_size, j->target_crc,
                                         "recover_target_open", "recover_target_read");
        if (target_old < 0) {
            RT_LOGE("operation=storage_replace stage=recover result=target_read_failed path=%s",
                    j->target);
            return MOS_ERR_IO;
        }
        bool is_old = (target_old == 0);
        bool is_new = false;
        if (!is_old) {
            int target_new = sr_file_matches(j->target, j->source_size,
                                             j->source_crc,
                                             "recover_target_open",
                                             "recover_target_read");
            if (target_new < 0) {
                RT_LOGE("operation=storage_replace stage=recover result=target_read_failed path=%s",
                        j->target);
                return MOS_ERR_IO;
            }
            is_new = (target_new == 0);
        }
        if (is_old || is_new) {
            if (b_exists) {
                int b_ok = sr_file_matches(backup, j->target_size, j->target_crc,
                                           "recover_backup_open",
                                           "recover_backup_read");
                if (b_ok == 0) {
                    if (sr_cleanup_pair(backup, slot_path, j->target) != 0) {
                        return MOS_ERR_IO;
                    }
                } else {
                    /* Target is already complete; do not delete a file at the
                     * reserved backup name that is not the journaled old bytes. */
                    RT_LOGW("operation=storage_replace stage=recover result=backup_mismatch_preserved path=%s",
                            j->target);
                    if (sr_unlink_step(slot_path, "cleanup_journal_unlink") != 0) {
                        return MOS_ERR_IO;
                    }
                }
            } else if (sr_unlink_step(slot_path, "cleanup_journal_unlink") != 0) {
                RT_LOGW("operation=storage_replace stage=recover result=journal_unlink_failed path=%s",
                        j->target);
                return MOS_ERR_IO;
            }
            RT_LOGI("operation=storage_replace stage=recover result=%s path=%s",
                    is_new ? "published_complete" : "previous_complete",
                    j->target);
            return MOS_OK;
        }
        RT_LOGE("operation=storage_replace stage=recover result=conflict_retained path=%s",
                j->target);
        return MOS_ERR_IO;
    }

    /* Target missing: the previous complete copy moved to the backup. */
    if (!b_exists) {
        RT_LOGE("operation=storage_replace stage=recover result=target_and_backup_missing path=%s",
                j->target);
        return MOS_ERR_IO;
    }
    int backup_ok = sr_file_matches(backup, j->target_size, j->target_crc,
                                    "recover_backup_open", "recover_backup_read");
    if (backup_ok != 0) {
        RT_LOGE("operation=storage_replace stage=recover result=backup_invalid path=%s",
                j->target);
        return MOS_ERR_IO;
    }
    if (sr_fail("restore_rename", backup) || rename(backup, j->target) != 0) {
        RT_LOGE("operation=storage_replace stage=recover result=restore_failed_retained path=%s",
                j->target);
        return MOS_ERR_IO;
    }
    if (sr_unlink_step(slot_path, "cleanup_journal_unlink") != 0) {
        RT_LOGW("operation=storage_replace stage=recover result=restored_journal_unlink_failed path=%s",
                j->target);
        return MOS_ERR_IO;
    }
    RT_LOGI("operation=storage_replace stage=recover result=restored_previous path=%s",
            j->target);
    return MOS_OK;
}

/* Scan the 4 fixed slots while holding the lock. Invalid/foreign slots are
 * skipped and never deleted. */
static int sr_recover_slots_locked(void) {
    int first_error = MOS_OK;
    for (int i = 0; i < SR_JOURNAL_SLOTS; ++i) {
        if (!sr_slot_path(i, s_ws.slot, sizeof(s_ws.slot))) {
            continue;
        }
        if (sr_load_journal(s_ws.slot, &s_ws.journal) != 0) {
            continue;
        }
        int rc = sr_recover_journal(&s_ws.journal, s_ws.slot);
        if (rc != MOS_OK && first_error == MOS_OK) {
            first_error = rc;
        }
    }
    return first_error;
}

mos_result_t mos_storage_replace_recover_all(void) {
    if (!sr_lock()) return MOS_ERR_IO;
    int rc = sr_recover_slots_locked();
    s_pending = (rc != MOS_OK);
    sr_unlock();
    return rc == MOS_OK ? MOS_OK : MOS_ERR_IO;
}

bool mos_storage_replace_recovery_pending(void) {
    if (!sr_lock()) return true;
    bool pending = s_pending;
    sr_unlock();
    return pending;
}

int mos_storage_replace_prepare_path(const char* full_path) {
    (void)full_path;
    if (!sr_lock()) return -1;
    if (!s_pending) {
        sr_unlock();
        return 0;
    }
    int rc = sr_recover_slots_locked();
    s_pending = (rc != MOS_OK);
    sr_unlock();
    return rc == MOS_OK ? 0 : -1;
}

/* ------------------------------------------------------- artifact checks */

static bool sr_target_artifact_protected_locked(const char* full) {
    if (full == NULL || full[0] == '\0') {
        return false;
    }
    for (int i = 0; i < SR_JOURNAL_SLOTS; ++i) {
        if (!sr_slot_path(i, s_ws.slot, sizeof(s_ws.slot))) {
            continue;
        }
        if (strcmp(full, s_ws.slot) == 0) {
            return sr_slot_valid(i);
        }
    }
    if (!sr_parse_backup_path(full, s_ws.target, sizeof(s_ws.target))) {
        return false;
    }
    return sr_any_valid_journal_for_target(s_ws.target);
}

bool mos_storage_replace_artifact_protected(const char* full_path) {
    if (!sr_lock()) return true;
    bool protected_path = sr_target_artifact_protected_locked(full_path);
    sr_unlock();
    return protected_path;
}

bool mos_storage_replace_artifact_hidden(const char* full_path) {
    return mos_storage_replace_artifact_protected(full_path);
}

/* ------------------------------------------------------------- replace */

static bool sr_slot_free(const char* slot) {
    struct stat st;
    if (sr_stat_path(slot, &st) == 0) {
        return false;
    }
    return errno == ENOENT;
}

#if defined(MOS_STORAGE_REPLACE_EMU_DIAG) && \
    defined(MOS_STORAGE_REPLACE_TEST_HOOKS)
static long sr_write_file_raw(const char* path, const char* text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        return -1;
    }
    size_t len = strlen(text);
    ssize_t wr = write(fd, text, len);
    int sync_rc = fsync(fd);
    int close_rc = close(fd);
    return (wr == (ssize_t)len && sync_rc == 0 && close_rc == 0) ? 0 : -1;
}
#endif

mos_result_t mos_storage_replace_file(const char* source, const char* destination) {
    if (source == NULL || destination == NULL || source[0] == '\0' ||
        destination[0] == '\0') {
        return MOS_ERR_INVALID;
    }
    if (!sr_sd_relative_valid(source) || !sr_sd_relative_valid(destination)) {
        return MOS_ERR_INVALID;
    }
    if (strlen(source) >= SR_JOURNAL_PATH_MAX ||
        strlen(destination) >= SR_JOURNAL_PATH_MAX) {
        return MOS_ERR_INVALID;
    }
    if (sr_reserved_slot_path(source) || sr_reserved_slot_path(destination)) {
        return MOS_ERR_INVALID;
    }

    if (!sr_lock()) return MOS_ERR_IO;
    if (s_pending) {
        int rc = sr_recover_slots_locked();
        if (rc != MOS_OK) {
            s_pending = true;
            sr_unlock();
            return MOS_ERR_IO;
        }
        s_pending = false;
    }

    struct stat st;
    if (strcmp(source, destination) == 0) {
        bool ok = sr_stat_path(destination, &st) == 0;
        sr_unlock();
        return ok ? MOS_OK : MOS_ERR_IO;
    }

    if (sr_stat_path(source, &st) != 0) {
        RT_LOGE("operation=storage_replace stage=source_stat result=failed path=%s",
                source);
        sr_unlock();
        return MOS_ERR_IO;
    }
    bool source_regular = S_ISREG(st.st_mode);
    int dst_rc = sr_stat_path(destination, &st);
    if (dst_rc != 0) {
        if (errno != ENOENT) {
            RT_LOGE("operation=storage_replace stage=target_stat result=failed path=%s",
                    destination);
            sr_unlock();
            return MOS_ERR_IO;
        }
        /* New destination: preserve legacy rename-to-new for files and dirs. */
        if (sr_fail("rename_new", destination) || rename(source, destination) != 0) {
            RT_LOGE("operation=storage_replace stage=rename_new result=failed path=%s",
                    destination);
            sr_unlock();
            return MOS_ERR_IO;
        }
        sr_unlock();
        return MOS_OK;
    }
    bool destination_regular = S_ISREG(st.st_mode);
    if (!source_regular || !destination_regular) {
        RT_LOGE("operation=storage_replace stage=types result=unsupported target=%s source=%s",
                destination, source);
        sr_unlock();
        return MOS_ERR_UNSUPPORTED;
    }

    if (!sr_backup_path_for(destination, s_ws.backup, sizeof(s_ws.backup))) {
        RT_LOGE("operation=storage_replace stage=backup_path result=invalid path=%s",
                destination);
        sr_unlock();
        return MOS_ERR_INVALID;
    }
    if (sr_stat_path(s_ws.backup, &st) == 0) {
        RT_LOGE("operation=storage_replace stage=backup result=reserved_collision path=%s",
                destination);
        sr_unlock();
        return MOS_ERR_IO;
    }
    if (errno != ENOENT) {
        sr_unlock();
        return MOS_ERR_IO;
    }

    bool slot_found = false;
    for (int i = 0; i < SR_JOURNAL_SLOTS; ++i) {
        if (!sr_slot_path(i, s_ws.slot, sizeof(s_ws.slot))) {
            continue;
        }
        if (sr_slot_free(s_ws.slot)) {
            slot_found = true;
            break;
        }
    }
    if (!slot_found) {
        RT_LOGE("operation=storage_replace stage=journal result=slots_full path=%s",
                destination);
        sr_unlock();
        return MOS_ERR_IO;
    }

    uint64_t source_size = 0;
    uint32_t source_crc = 0;
    if (sr_file_crc(source, "crc_source_open", "crc_source_read", &source_size,
                    &source_crc) != 0) {
        RT_LOGE("operation=storage_replace stage=source_read result=failed path=%s",
                source);
        sr_unlock();
        return MOS_ERR_IO;
    }
    uint64_t target_size = 0;
    uint32_t target_crc = 0;
    if (sr_file_crc(destination, "crc_target_open", "crc_target_read", &target_size,
                    &target_crc) != 0) {
        RT_LOGE("operation=storage_replace stage=target_read result=failed path=%s",
                destination);
        sr_unlock();
        return MOS_ERR_IO;
    }

    memset(&s_ws.journal, 0, sizeof(s_ws.journal));
    s_ws.journal.token = ++s_token_counter;
    if (s_ws.journal.token == 0) {
        s_ws.journal.token = ++s_token_counter;
    }
    s_ws.journal.state = SR_JOURNAL_STATE_PREPARED;
    s_ws.journal.target_size = target_size;
    s_ws.journal.source_size = source_size;
    s_ws.journal.target_crc = target_crc;
    s_ws.journal.source_crc = source_crc;
    snprintf(s_ws.journal.target, sizeof(s_ws.journal.target), "%s", destination);
    snprintf(s_ws.journal.source, sizeof(s_ws.journal.source), "%s", source);
    sr_journal_encode(&s_ws.journal, s_ws.journal_bytes);

    /* 5. Create the journal exclusively, write once, fsync, close. */
    if (sr_fail("journal_open", s_ws.slot)) {
        sr_unlock();
        return MOS_ERR_IO;
    }
    int jfd = open(s_ws.slot, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (jfd < 0) {
        RT_LOGE("operation=storage_replace stage=journal_open result=failed path=%s",
                destination);
        sr_unlock();
        return MOS_ERR_IO;
    }
    bool journal_failed = false;
    if (sr_fail("journal_write", s_ws.slot)) {
        journal_failed = true;
    } else {
        size_t want = SR_JOURNAL_SIZE;
        ssize_t wr;
        int limit = sr_write_limit();
        if (limit > 0 && (size_t)limit < want) {
            /* Deliberate short write: production checks the returned count. */
            wr = write(jfd, s_ws.journal_bytes, (size_t)limit);
        } else {
            wr = write(jfd, s_ws.journal_bytes, want);
        }
        if (wr != (ssize_t)want) {
            RT_LOGE("operation=storage_replace stage=journal_write result=%s path=%s",
                    (wr >= 0 && (size_t)wr < want) ? "short_write" : "failed",
                    destination);
            journal_failed = true;
        }
    }
    if (!journal_failed &&
        (sr_fail("journal_fsync", s_ws.slot) || fsync(jfd) != 0)) {
        RT_LOGE("operation=storage_replace stage=journal_fsync result=failed path=%s",
                destination);
        journal_failed = true;
    }
    int close_rc = close(jfd);
    if (sr_fail("journal_close", s_ws.slot) || close_rc != 0) {
        if (!journal_failed) {
            RT_LOGE("operation=storage_replace stage=journal_close result=failed path=%s",
                    destination);
        }
        journal_failed = true;
    }
    if (journal_failed) {
        (void)sr_unlink_step(s_ws.slot, "cleanup_journal_unlink");
        sr_unlock();
        return MOS_ERR_IO;
    }

    /* 6. Move the live destination to the owned sibling backup. */
    if (sr_fail("backup_rename", destination) ||
        rename(destination, s_ws.backup) != 0) {
        RT_LOGE("operation=storage_replace stage=backup_rename result=failed path=%s",
                destination);
        if (sr_unlink_step(s_ws.slot, "cleanup_journal_unlink") != 0) {
            s_pending = true;
        }
        sr_unlock();
        return MOS_ERR_IO;
    }

    /* 7. Validate the moved backup before publishing the new target. */
    int backup_ok = sr_file_matches(s_ws.backup, target_size, target_crc,
                                    "backup_validate_open", "backup_validate_read");
    if (backup_ok != 0) {
        RT_LOGE("operation=storage_replace stage=backup_validate result=failed path=%s",
                destination);
        bool restored = false;
        if (!sr_fail("restore_rename", s_ws.backup) &&
            rename(s_ws.backup, destination) == 0) {
            restored = true;
        }
        if (restored) {
            if (sr_unlink_step(s_ws.slot, "cleanup_journal_unlink") != 0) {
                s_pending = true;
            }
        } else {
            s_pending = true;
            RT_LOGE("operation=storage_replace stage=restore result=failed_retained path=%s",
                    destination);
        }
        sr_unlock();
        return MOS_ERR_IO;
    }

    /* 8. Publish the replacement by renaming the source onto the target.
     * The destination is currently absent; on FAT this is a valid rename. */
    if (sr_fail("publish_rename", source) || rename(source, destination) != 0) {
        RT_LOGE("operation=storage_replace stage=publish_rename result=failed path=%s",
                destination);
        if (sr_fail("restore_rename", s_ws.backup) ||
            rename(s_ws.backup, destination) != 0) {
            s_pending = true;
            RT_LOGE("operation=storage_replace stage=restore result=failed_retained path=%s",
                    destination);
            sr_unlock();
            return MOS_ERR_IO;
        }
        if (sr_unlink_step(s_ws.slot, "cleanup_journal_unlink") != 0) {
            s_pending = true;
        }
        sr_unlock();
        return MOS_ERR_IO;
    }

    /* 9. New target is complete. Cleanup leftovers are best effort; on error
     * the journal+backup stay owned/hidden and recovery clears them. */
    if (sr_cleanup_pair(s_ws.backup, s_ws.slot, destination) != 0) {
        s_pending = true;
    }
    sr_unlock();
    return MOS_OK;
}

/* ----------------------------------------------------- emulator diagnostic */

#if defined(MOS_STORAGE_REPLACE_EMU_DIAG) && \
    defined(MOS_STORAGE_REPLACE_TEST_HOOKS)

static int s_diag_fail_mask; /* 1 publish, 2 restore */

/* Emulator-only fixture paths: separate statics so they never alias the shared
 * replacement workspace while diag calls mos_storage_replace_file/recovery. */
static char s_diag_dir[SR_JOURNAL_PATH_MAX];
static char s_diag_target[SR_JOURNAL_PATH_MAX];
static char s_diag_source[SR_JOURNAL_PATH_MAX];
static char s_diag_backup[SR_BACKUP_PATH_MAX];
static char s_diag_slot[SR_JOURNAL_PATH_MAX];
static char s_diag_read_buf[64];

static int sr_diag_inject(void* ctx, const char* step, const char* path) {
    (void)ctx;
    (void)path;
    if (s_diag_fail_mask & 1 && strcmp(step, "publish_rename") == 0) {
        return 1;
    }
    if (s_diag_fail_mask & 2 && strcmp(step, "restore_rename") == 0) {
        return 1;
    }
    return 0;
}

static bool sr_diag_file_equals(const char* path, const char* text) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    ssize_t n = read(fd, s_diag_read_buf, sizeof(s_diag_read_buf));
    close(fd);
    size_t len = strlen(text);
    return n >= 0 && (size_t)n == len &&
           memcmp(s_diag_read_buf, text, len) == 0;
}

static bool sr_diag_artifacts_clear(const char* backup) {
    struct stat st;
    if (sr_stat_path(backup, &st) == 0) {
        return false;
    }
    for (int i = 0; i < SR_JOURNAL_SLOTS; ++i) {
        if (!sr_slot_path(i, s_diag_slot, sizeof(s_diag_slot))) {
            return false;
        }
        if (sr_stat_path(s_diag_slot, &st) == 0) {
            return false;
        }
    }
    return true;
}

void mos_storage_replace_emulator_diag(void) {
    static bool s_diag_done;
    if (s_diag_done) {
        return;
    }
    const char* root = mos_rt_sd_root();
    if (root == NULL || root[0] == '\0') {
        return;
    }
    s_diag_done = true;
    if (snprintf(s_diag_dir, sizeof(s_diag_dir),
                 "%s/metalio/e-ink/user/.p108diag", root) >=
            (int)sizeof(s_diag_dir) ||
        !mos_mkdir_p(s_diag_dir) ||
        snprintf(s_diag_target, sizeof(s_diag_target), "%s/save.txt",
                 s_diag_dir) >= (int)sizeof(s_diag_target) ||
        snprintf(s_diag_source, sizeof(s_diag_source), "%s/save.tmp",
                 s_diag_dir) >= (int)sizeof(s_diag_source) ||
        !sr_backup_path_for(s_diag_target, s_diag_backup,
                            sizeof(s_diag_backup))) {
        RT_LOGE("operation=storage_replace stage=emu_diag result=FAIL reason=setup");
        return;
    }
    char* dir = s_diag_dir;
    char* target = s_diag_target;
    char* source = s_diag_source;
    char* backup = s_diag_backup;
    mos_storage_replace_test_hook_t hook;
    memset(&hook, 0, sizeof(hook));
    hook.inject = sr_diag_inject;

    mos_storage_replace_set_test_hook(NULL);
    (void)unlink(target);
    (void)unlink(source);
    (void)unlink(backup);

    bool ok = true;
    /* Case 1: existing-destination replacement on the real FAT wrapper. */
    ok = ok && sr_write_file_raw(target, "old-complete-1") == 0;
    ok = ok && sr_write_file_raw(source, "new-complete-1") == 0;
    mos_result_t rc = mos_storage_replace_file(source, target);
    ok = ok && rc == MOS_OK && sr_diag_file_equals(target, "new-complete-1") &&
         sr_stat_path(source, &(struct stat){0}) != 0 &&
         sr_diag_artifacts_clear(backup);

    /* Case 2: injected publish+restore failure leaves target moved and backup
     * retained; a replay restores the previous complete bytes. */
    (void)unlink(target);
    (void)unlink(source);
    ok = ok && sr_write_file_raw(target, "old-complete-2") == 0;
    ok = ok && sr_write_file_raw(source, "new-complete-2") == 0;
    s_diag_fail_mask = 3;
    mos_storage_replace_set_test_hook(&hook);
    rc = mos_storage_replace_file(source, target);
    mos_storage_replace_set_test_hook(NULL);
    s_diag_fail_mask = 0;
    ok = ok && rc != MOS_OK && sr_stat_path(target, &(struct stat){0}) != 0 &&
         sr_diag_file_equals(source, "new-complete-2") &&
         sr_diag_file_equals(backup, "old-complete-2");
    rc = mos_storage_replace_recover_all();
    ok = ok && rc == MOS_OK && sr_diag_file_equals(target, "old-complete-2") &&
         sr_diag_file_equals(source, "new-complete-2") &&
         sr_diag_artifacts_clear(backup);

    if (ok) {
        RT_LOGI("operation=storage_replace stage=emu_diag result=PASS");
    } else {
        RT_LOGE("operation=storage_replace stage=emu_diag result=FAIL");
    }
    (void)unlink(target);
    (void)unlink(source);
    (void)unlink(backup);
    (void)rmdir(dir);
}
#endif
