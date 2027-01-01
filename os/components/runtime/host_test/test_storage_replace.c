/* Host regression tests for P1-08 safe shared save replacement/recovery.
 *
 * Uses real files under the test SD root, a FAT-like no-overwrite rename
 * wrapper (test_main.c) and the module's fault hook to exercise every
 * protocol step, restart replay, reserved-name collisions, permissions,
 * symlink escapes and concurrent writers.
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mos_api.h"
#include "mos_rt.h"
#include "mos_storage_replace.h"

extern void mos_host_set_fat_no_overwrite(bool enabled);
extern void mos_host_set_sd_root(const char* root);

static int s_failures;

#define CHECK(cond, ...)                                                        \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++s_failures;                                                       \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                \
            fprintf(stderr, __VA_ARGS__);                                       \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

/* All fixture path construction is checked instead of trusting truncation. */
static int test_snprintf(char* out, size_t cap, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));
static int test_snprintf(char* out, size_t cap, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int length = vsnprintf(out, cap, fmt, args);
    va_end(args);
    CHECK(length >= 0 && (size_t)length < cap, "fixture path/text overflow");
    return length;
}

static bool write_text(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (f == NULL) {
        return false;
    }
    size_t len = strlen(text);
    bool ok = fwrite(text, 1, len, f) == len;
    if (fclose(f) != 0) {
        ok = false;
    }
    return ok;
}

static bool read_text(const char* path, char* out, size_t cap) {
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = '\0';
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    size_t got = fread(out, 1, cap - 1, f);
    out[got] = '\0';
    fclose(f);
    return true;
}

static bool file_equals(const char* path, const char* text) {
    char buf[512];
    return read_text(path, buf, sizeof(buf)) && strcmp(buf, text) == 0;
}

static bool path_exists(const char* path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static void slot_path(const char* sd, int index, char* out, size_t cap) {
    test_snprintf(out, cap, "%s/metalio/e-ink/.mosrep.journal.%d", sd, index);
}

static void backup_path_for(const char* target, char* out, size_t cap) {
    const char* slash = strrchr(target, '/');
    const char* base = slash != NULL ? slash + 1 : target;
    test_snprintf(out, cap, "%.*s/.mosrep.%s.backup", (int)(slash - target), target,
             base);
}

static void clear_slots(const char* sd) {
    for (int i = 0; i < 4; ++i) {
        char slot[512];
        slot_path(sd, i, slot, sizeof(slot));
        unlink(slot);
    }
}

static bool any_slot_exists(const char* sd) {
    for (int i = 0; i < 4; ++i) {
        char slot[512];
        slot_path(sd, i, slot, sizeof(slot));
        if (path_exists(slot)) {
            return true;
        }
    }
    return false;
}

static int slot_existing_count(const char* sd) {
    int count = 0;
    for (int i = 0; i < 4; ++i) {
        char slot[512];
        slot_path(sd, i, slot, sizeof(slot));
        if (path_exists(slot)) {
            ++count;
        }
    }
    return count;
}

static bool make_case_dir(const char* sd, const char* name, char* out,
                          size_t cap) {
    test_snprintf(out, cap, "%s/metalio/e-ink/user/sr/%s", sd, name);
    return mos_mkdir_p(out);
}

static void clear_test_base(const char* sd) {
    char base[512];
    test_snprintf(base, sizeof(base), "%s/metalio/e-ink/user/sr", sd);
    mos_rm_rf(base);
    clear_slots(sd);
    mos_storage_replace_set_test_hook(NULL);
    (void)mos_storage_replace_recover_all();
}

/* --------------------------------------------------------------- hook */

typedef struct {
    const char* fail1;
    const char* fail2;
} hook_ctx_t;

static int hook_inject(void* ctx, const char* step, const char* path) {
    (void)path;
    hook_ctx_t* h = (hook_ctx_t*)ctx;
    if (h != NULL) {
        if (h->fail1 != NULL && strcmp(step, h->fail1) == 0) {
            return 1;
        }
        if (h->fail2 != NULL && strcmp(step, h->fail2) == 0) {
            return 1;
        }
    }
    return 0;
}

/* ----------------------------------------------------- normal/FAT cases */

static void test_normal_fat(const char* sd) {
    char dir[512];
    CHECK(make_case_dir(sd, "normal", dir, sizeof(dir)), "make normal dir");
    mos_host_set_fat_no_overwrite(true);
    clear_slots(sd);

    char target[512], source[512], backup[512];
    test_snprintf(target, sizeof(target), "%s/note.txt", dir);
    test_snprintf(source, sizeof(source), "%s/note.tmp", dir);
    backup_path_for(target, backup, sizeof(backup));

    CHECK(write_text(target, "old-complete-0123456789"), "seed old");
    CHECK(write_text(source, "new-complete-ABCDEFGHIJ"),
          "seed replacement temp");

    CHECK(mos_storage_replace_file(source, target) == MOS_OK,
          "existing-destination replace on FAT-like backend");
    CHECK(file_equals(target, "new-complete-ABCDEFGHIJ"),
          "target has replacement bytes");
    CHECK(!path_exists(source), "source moved away");
    CHECK(!path_exists(backup), "backup cleaned after success");
    CHECK(!any_slot_exists(sd), "journal cleaned after success");

    /* Rename-to-new file still works. */
    char source2[512], target2[512];
    test_snprintf(source2, sizeof(source2), "%s/fresh.tmp", dir);
    test_snprintf(target2, sizeof(target2), "%s/fresh.txt", dir);
    CHECK(write_text(source2, "fresh-bytes"), "seed fresh source");
    CHECK(mos_storage_replace_file(source2, target2) == MOS_OK,
          "rename-to-new file");
    CHECK(file_equals(target2, "fresh-bytes") && !path_exists(source2),
          "rename-to-new bytes");

    /* New directory rename still works. */
    char srcdir[512], dstdir[512], srcfile[512], dstfile[512];
    test_snprintf(srcdir, sizeof(srcdir), "%s/dir-src", dir);
    test_snprintf(dstdir, sizeof(dstdir), "%s/dir-dst", dir);
    test_snprintf(srcfile, sizeof(srcfile), "%s/a.txt", srcdir);
    test_snprintf(dstfile, sizeof(dstfile), "%s/a.txt", dstdir);
    CHECK(mos_mkdir_p(srcdir) && write_text(srcfile, "dir-bytes"),
          "seed dir");
    CHECK(mos_storage_replace_file(srcdir, dstdir) == MOS_OK,
          "new-dir rename");
    CHECK(mos_dir_exists(dstdir) && file_equals(dstfile, "dir-bytes") &&
              !path_exists(srcdir),
          "directory moved intact");

    /* Existing directory destination fails explicitly and changes nothing. */
    char srcdir2[512], dstdir2[512], keep[512];
    test_snprintf(srcdir2, sizeof(srcdir2), "%s/dir-src2", dir);
    test_snprintf(dstdir2, sizeof(dstdir2), "%s/dir-dst2", dir);
    test_snprintf(keep, sizeof(keep), "%s/keep.txt", dstdir2);
    CHECK(mos_mkdir_p(srcdir2) && mos_mkdir_p(dstdir2) &&
              write_text(keep, "keep-dir"),
          "seed existing dirs");
    CHECK(mos_storage_replace_file(srcdir2, dstdir2) == MOS_ERR_UNSUPPORTED,
          "existing dir destination rejected");
    CHECK(mos_dir_exists(srcdir2) && mos_dir_exists(dstdir2) &&
              file_equals(keep, "keep-dir"),
          "directory collision unchanged");

    /* Same path is a no-op success. */
    CHECK(mos_storage_replace_file(target, target) == MOS_OK,
          "same-path rename");

    mos_host_set_fat_no_overwrite(false);
}

/* ------------------------------------------------- missing/short/invalid */

static void test_missing_and_scope(const char* sd) {
    char dir[512];
    CHECK(make_case_dir(sd, "missing", dir, sizeof(dir)), "make missing dir");
    clear_slots(sd);
    char target[512], source[512], backup[512], slot[512];
    test_snprintf(target, sizeof(target), "%s/keep.txt", dir);
    test_snprintf(source, sizeof(source), "%s/nope.tmp", dir);
    backup_path_for(target, backup, sizeof(backup));
    slot_path(sd, 0, slot, sizeof(slot));

    CHECK(write_text(target, "old"), "seed target");
    CHECK(mos_storage_replace_file(source, target) == MOS_ERR_IO,
          "missing source rejected");
    CHECK(file_equals(target, "old") && !path_exists(backup) &&
              !any_slot_exists(sd),
          "missing source leaves target and no artifacts");

    test_snprintf(source, sizeof(source), "%s/new.tmp", dir);
    CHECK(write_text(source, "new"), "seed source for missing target");
    unlink(target);
    CHECK(mos_storage_replace_file(source, target) == MOS_OK,
          "missing destination rename");
    CHECK(file_equals(target, "new") && !path_exists(source),
          "missing destination moved");

    CHECK(mos_storage_replace_file(target, target) == MOS_OK,
          "same existing path");
    unlink(target);
    CHECK(mos_storage_replace_file(target, target) == MOS_ERR_IO,
          "same missing path fails");

    /* Traversal / outside root / reserved slot paths rejected before I/O. */
    CHECK(mos_storage_replace_file(source, "/tmp/outside") == MOS_ERR_INVALID,
          "outside-root destination rejected");
    char traversal[600];
    test_snprintf(traversal, sizeof(traversal), "%s/../escape.txt", dir);
    CHECK(mos_storage_replace_file(source, traversal) == MOS_ERR_INVALID,
          "traversal path rejected");
    CHECK(mos_storage_replace_file(slot, target) == MOS_ERR_INVALID,
          "reserved journal slot source rejected");
    CHECK(mos_storage_replace_file(source, slot) == MOS_ERR_INVALID,
          "reserved journal slot destination rejected");
}

/* --------------------------------------------------- every step failure */

typedef struct {
    const char* name;
    const char* fail1;
    const char* fail2;
    int write_limit;
    bool rc_ok;
    /* target before recovery: 0 missing, 1 old, 2 new */
    int target_before;
    bool source_before;
    /* backup before: 0 none, 1 old */
    int backup_before;
    bool slot_before;
    bool slot_survives_recovery; /* intentional invalid partial slot */
    int target_after;
} step_case_t;

static void run_step_case(const char* sd, const step_case_t* c) {
    char dir[512];
    CHECK(make_case_dir(sd, c->name, dir, sizeof(dir)), "make %s dir",
          c->name);
    clear_slots(sd);
    char target[512], source[512], backup[512];
    test_snprintf(target, sizeof(target), "%s/note.txt", dir);
    test_snprintf(source, sizeof(source), "%s/note.tmp", dir);
    backup_path_for(target, backup, sizeof(backup));
    CHECK(write_text(target, "old-step-bytes"), "seed %s target", c->name);
    CHECK(write_text(source, "new-step-bytes"), "seed %s source", c->name);

    hook_ctx_t hctx = {c->fail1, c->fail2};
    mos_storage_replace_test_hook_t hook;
    memset(&hook, 0, sizeof(hook));
    hook.ctx = &hctx;
    hook.inject = hook_inject;
    hook.journal_write_limit = c->write_limit;
    mos_storage_replace_set_test_hook(&hook);

    mos_result_t rc = mos_storage_replace_file(source, target);
    mos_storage_replace_set_test_hook(NULL);

    CHECK(c->rc_ok ? rc == MOS_OK : rc == MOS_ERR_IO,
          "%s result %d expected %s", c->name, (int)rc,
          c->rc_ok ? "OK" : "IO");
    bool t_exists = path_exists(target);
    if (c->target_before == 0) {
        CHECK(!t_exists, "%s target should be missing before recovery",
              c->name);
    } else if (c->target_before == 1) {
        CHECK(file_equals(target, "old-step-bytes"),
              "%s target should be old before recovery", c->name);
    } else {
        CHECK(file_equals(target, "new-step-bytes"),
              "%s target should be new before recovery", c->name);
    }
    CHECK(path_exists(source) == c->source_before,
          "%s source retention mismatch", c->name);
    if (c->backup_before == 0) {
        CHECK(!path_exists(backup), "%s backup should be absent", c->name);
    } else {
        CHECK(file_equals(backup, "old-step-bytes"),
              "%s backup should hold old bytes", c->name);
    }
    CHECK(any_slot_exists(sd) == c->slot_before,
          "%s journal presence mismatch", c->name);

    /* Restart replay: clear faults, run recovery from the bounded slots. */
    CHECK(mos_storage_replace_recover_all() == MOS_OK,
          "%s recovery replay", c->name);
    if (c->target_after == 1) {
        CHECK(file_equals(target, "old-step-bytes"),
              "%s target old after recovery", c->name);
    } else {
        CHECK(file_equals(target, "new-step-bytes"),
              "%s target new after recovery", c->name);
    }
    CHECK(!path_exists(backup), "%s backup cleaned by recovery", c->name);
    if (c->slot_survives_recovery) {
        CHECK(slot_existing_count(sd) == 1,
              "%s invalid partial slot left untouched for cleanup", c->name);
        clear_slots(sd);
    } else {
        CHECK(!any_slot_exists(sd), "%s journal cleaned by recovery",
              c->name);
    }
}

static void test_all_step_failures(const char* sd) {
    mos_host_set_fat_no_overwrite(true);
    static const step_case_t cases[] = {
        {"crc_source_open", "crc_source_open", NULL, 0, false, 1, true, 0, false, false, 1},
        {"crc_source_read", "crc_source_read", NULL, 0, false, 1, true, 0, false, false, 1},
        {"crc_target_open", "crc_target_open", NULL, 0, false, 1, true, 0, false, false, 1},
        {"crc_target_read", "crc_target_read", NULL, 0, false, 1, true, 0, false, false, 1},
        {"journal_open", "journal_open", NULL, 0, false, 1, true, 0, false, false, 1},
        {"journal_write", "journal_write", NULL, 0, false, 1, true, 0, false, false, 1},
        {"journal_short_write", NULL, NULL, 12, false, 1, true, 0, false, false, 1},
        {"journal_fsync", "journal_fsync", NULL, 0, false, 1, true, 0, false, false, 1},
        {"journal_close", "journal_close", NULL, 0, false, 1, true, 0, false, false, 1},
        {"journal_write_unlink_fail", "journal_write", "cleanup_journal_unlink", 0, false, 1, true, 0, true, true, 1},
        {"backup_rename", "backup_rename", NULL, 0, false, 1, true, 0, false, false, 1},
        {"backup_validate_open", "backup_validate_open", NULL, 0, false, 1, true, 0, false, false, 1},
        {"backup_validate_read", "backup_validate_read", NULL, 0, false, 1, true, 0, false, false, 1},
        {"publish_rename", "publish_rename", NULL, 0, false, 1, true, 0, false, false, 1},
        {"publish_restore_fail", "publish_rename", "restore_rename", 0, false, 0, true, 1, true, false, 1},
        {"cleanup_backup_unlink", "cleanup_backup_unlink", NULL, 0, true, 2, false, 1, true, false, 2},
        {"cleanup_journal_unlink", "cleanup_journal_unlink", NULL, 0, true, 2, false, 0, true, false, 2},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        run_step_case(sd, &cases[i]);
    }
    mos_storage_replace_set_test_hook(NULL);
    clear_slots(sd);
    mos_host_set_fat_no_overwrite(false);
}

/* ---------------------------------------------------- reserved collisions */

static void test_reserved_collisions(const char* sd) {
    mos_host_set_fat_no_overwrite(true);
    char dir[512];
    CHECK(make_case_dir(sd, "collision", dir, sizeof(dir)),
          "make collision dir");
    clear_slots(sd);

    char target[512], source[512], backup[512];
    test_snprintf(target, sizeof(target), "%s/save.txt", dir);
    test_snprintf(source, sizeof(source), "%s/save.tmp", dir);
    backup_path_for(target, backup, sizeof(backup));

    /* A user file at the reserved backup name is never taken over/deleted. */
    CHECK(write_text(target, "old"), "seed target");
    CHECK(write_text(source, "new"), "seed source");
    CHECK(write_text(backup, "user-owned-backup-name"),
          "seed foreign backup name");
    CHECK(mos_storage_replace_file(source, target) == MOS_ERR_IO,
          "reserved backup collision fails");
    CHECK(file_equals(target, "old") && file_equals(source, "new") &&
              file_equals(backup, "user-owned-backup-name"),
          "foreign reserved file preserved");
    CHECK(any_slot_exists(sd) == false, "collision creates no journal");
    unlink(backup);
    unlink(source);
    unlink(target);

    /* Malformed journal slot is ignored by recovery and never deleted; a
     * replacement uses the next free slot. */
    char slot0[512], slot1[512];
    slot_path(sd, 0, slot0, sizeof(slot0));
    slot_path(sd, 1, slot1, sizeof(slot1));
    CHECK(write_text(slot0, "not-a-journal"), "seed malformed slot");
    CHECK(mos_storage_replace_recover_all() == MOS_OK,
          "malformed journal ignored by recovery");
    CHECK(file_equals(slot0, "not-a-journal"),
          "malformed foreign slot not deleted");
    CHECK(write_text(target, "old2"), "seed target2");
    CHECK(write_text(source, "new2"), "seed source2");
    CHECK(mos_storage_replace_file(source, target) == MOS_OK,
          "replacement uses next free slot");
    CHECK(file_equals(target, "new2") && file_equals(slot0, "not-a-journal"),
          "foreign slot intact after replacement");
    CHECK(!path_exists(slot1), "second slot cleaned");
    unlink(slot0);

    /* All four slots occupied by foreign files: fail explicitly, leave them. */
    for (int i = 0; i < 4; ++i) {
        char slot[512], text[32];
        slot_path(sd, i, slot, sizeof(slot));
        test_snprintf(text, sizeof(text), "foreign-%d", i);
        CHECK(write_text(slot, text), "seed foreign slot %d", i);
    }
    CHECK(write_text(target, "old3"), "seed target3");
    CHECK(write_text(source, "new3"), "seed source3");
    CHECK(mos_storage_replace_file(source, target) == MOS_ERR_IO,
          "all slots occupied fails");
    CHECK(file_equals(target, "old3") && file_equals(source, "new3"),
          "slot-full leaves target/source intact");
    for (int i = 0; i < 4; ++i) {
        char slot[512], text[32];
        slot_path(sd, i, slot, sizeof(slot));
        test_snprintf(text, sizeof(text), "foreign-%d", i);
        CHECK(file_equals(slot, text), "foreign slot %d preserved", i);
    }
    clear_slots(sd);

    /* Backup invalid after a crash: restore fails, backup+journal retained. */
    char crashdir[512];
    CHECK(make_case_dir(sd, "crash_bad_backup", crashdir, sizeof(crashdir)),
          "make crash dir");
    char ctgt[512], csrc[512], cbak[512];
    test_snprintf(ctgt, sizeof(ctgt), "%s/save.txt", crashdir);
    test_snprintf(csrc, sizeof(csrc), "%s/save.tmp", crashdir);
    backup_path_for(ctgt, cbak, sizeof(cbak));
    CHECK(write_text(ctgt, "old-crash"), "seed crash target");
    CHECK(write_text(csrc, "new-crash"), "seed crash source");
    hook_ctx_t hctx = {"publish_rename", "restore_rename"};
    mos_storage_replace_test_hook_t hook;
    memset(&hook, 0, sizeof(hook));
    hook.ctx = &hctx;
    hook.inject = hook_inject;
    mos_storage_replace_set_test_hook(&hook);
    CHECK(mos_storage_replace_file(csrc, ctgt) == MOS_ERR_IO,
          "forced double rename failure");
    mos_storage_replace_set_test_hook(NULL);
    CHECK(!path_exists(ctgt) && file_equals(cbak, "old-crash") &&
              any_slot_exists(sd),
          "failed restore retains backup+journal target missing");
    CHECK(write_text(cbak, "tampered"), "tamper backup");
    CHECK(mos_storage_replace_recover_all() == MOS_ERR_IO,
          "invalid backup restore reports IO");
    CHECK(!path_exists(ctgt) && file_equals(cbak, "tampered") &&
              any_slot_exists(sd),
          "failed restore retains data+journal");
    /* Missing backup also reports IO and retains journal. */
    unlink(cbak);
    CHECK(mos_storage_replace_recover_all() == MOS_ERR_IO,
          "missing backup reports IO");
    CHECK(any_slot_exists(sd), "missing backup retains journal");
    /* Clean the deliberately broken journal for later tests. */
    clear_slots(sd);
    CHECK(mos_storage_replace_recover_all() == MOS_OK, "clear pending state");

    /* Restore retry failure on a valid backup, then successful replay. */
    char rdir[512];
    CHECK(make_case_dir(sd, "restore_retry", rdir, sizeof(rdir)),
          "make restore retry dir");
    char rtgt[512], rsrc[512], rbck[512];
    test_snprintf(rtgt, sizeof(rtgt), "%s/save.txt", rdir);
    test_snprintf(rsrc, sizeof(rsrc), "%s/save.tmp", rdir);
    backup_path_for(rtgt, rbck, sizeof(rbck));
    CHECK(write_text(rtgt, "old-retry"), "seed retry target");
    CHECK(write_text(rsrc, "new-retry"), "seed retry source");
    mos_storage_replace_set_test_hook(&hook);
    CHECK(mos_storage_replace_file(rsrc, rtgt) == MOS_ERR_IO,
          "create crash state for retry");
    mos_storage_replace_set_test_hook(NULL);
    hook_ctx_t only_restore = {"restore_rename", NULL};
    hook.ctx = &only_restore;
    mos_storage_replace_set_test_hook(&hook);
    CHECK(mos_storage_replace_recover_all() == MOS_ERR_IO,
          "restore rename failure reports IO");
    CHECK(!path_exists(rtgt) && file_equals(rbck, "old-retry") &&
              any_slot_exists(sd),
          "restore failure keeps recoverable backup+journal");
    mos_storage_replace_set_test_hook(NULL);
    CHECK(mos_storage_replace_recover_all() == MOS_OK,
          "restore replay succeeds");
    CHECK(file_equals(rtgt, "old-retry") && !path_exists(rbck) &&
              !any_slot_exists(sd),
          "restore replay restores previous complete bytes");

    mos_host_set_fat_no_overwrite(false);
}

/* ------------------------------------------ ABI permissions/symlink/UI */

static void make_app(const char* sd, const char* id, const char* perms) {
    char root[512], path[600];
    test_snprintf(root, sizeof(root), "%s/metalio/e-ink/apps/%s", sd, id);
    CHECK(mos_mkdir_p(root), "mkdir app %s", id);
    test_snprintf(path, sizeof(path), "%s/app.elf", root);
    CHECK(write_text(path, "fake"), "write elf %s", id);
    test_snprintf(path, sizeof(path), "%s/manifest.json", root);
    char manifest[512];
    test_snprintf(manifest, sizeof(manifest),
             "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"1.0.0\",\"abiVersion\":2,"
             "\"entry\":\"app.elf\",\"permissions\":%s}",
             id, id, perms);
    CHECK(write_text(path, manifest), "write manifest %s", id);
}

static void test_abi_integration(const char* sd) {
    mos_host_set_fat_no_overwrite(true);
    clear_slots(sd);
    mos_storage_replace_set_test_hook(NULL);
    (void)mos_storage_replace_recover_all();
    make_app(sd, "sr_reader", "[\"user-read\"]");
    make_app(sd, "sr_writer", "[\"user-write\"]");
    mos_abi_init();
    mos_registry_scan();

    char dir[512], target[512], temp[512], backup[512];
    CHECK(make_case_dir(sd, "abi", dir, sizeof(dir)), "make abi dir");
    test_snprintf(target, sizeof(target), "%s/doc.txt", dir);
    test_snprintf(temp, sizeof(temp), "%s/doc.tmp", dir);
    backup_path_for(target, backup, sizeof(backup));
    CHECK(write_text(target, "old-abi"), "seed abi target");
    CHECK(write_text(temp, "new-abi"), "seed abi temp");

    const char* rel_target = "user/sr/abi/doc.txt";
    const char* rel_temp = "user/sr/abi/doc.tmp";
    const char* rel_backup = "user/sr/abi/.mosrep.doc.txt.backup";

   /* user-read cannot mutate or rename. */
    mos_abi_bind_app("sr_reader");
    const struct mos_api* api = mos_abi_table();
    CHECK(api->file_rename(NULL, rel_temp, rel_target) == MOS_ERR_DENIED,
          "user-read rename denied");
    CHECK(file_equals(target, "old-abi") && file_equals(temp, "new-abi"),
          "denied rename unchanged");
    CHECK(api->file_open(NULL, rel_target, MOS_FILE_WRITE) == NULL,
          "user-read write open denied");

    /* user-write replaces existing destination safely through ABI. */
    mos_abi_bind_app("sr_writer");
    api = mos_abi_table();
    CHECK(api->file_rename(NULL, rel_temp, rel_target) == MOS_OK,
          "user-write safe replace through ABI");
    CHECK(file_equals(target, "new-abi") && !path_exists(temp) &&
              !path_exists(backup) && !any_slot_exists(sd),
          "ABI replacement bytes and cleanup");

    /* Path traversal denied/invalid. */
    CHECK(api->file_rename(NULL, rel_target, "user/../evil.txt") ==
              MOS_ERR_INVALID,
          "ABI traversal rejected");
    CHECK(api->file_rename(NULL, rel_target, "user//double.txt") ==
              MOS_ERR_INVALID,
          "ABI empty segment rejected");

    /* Reserved collision through ABI: create user file at backup name. */
    CHECK(write_text(temp, "new2"), "seed abi temp2");
    CHECK(write_text(backup, "user-backup-file"), "seed foreign backup");
    CHECK(api->file_rename(NULL, rel_temp, rel_target) == MOS_ERR_IO,
          "ABI reserved backup collision fails");
    CHECK(file_equals(target, "new-abi") &&
              file_equals(backup, "user-backup-file"),
          "ABI collision preserves files");
    /* Foreign reserved-name file stays visible/openable. */
    void* fh = api->file_open(NULL, rel_backup, MOS_FILE_READ);
    CHECK(fh != NULL, "foreign reserved-name file still openable");
    if (fh != NULL) {
        api->file_close(NULL, fh);
    }
    char list[2048];
    int32_t n = api->dir_list(NULL, "user/sr/abi", list, sizeof(list));
    CHECK(n > 0 && strstr(list, "\"name\":\".mosrep.doc.txt.backup\"") != NULL,
          "foreign reserved file listed: %s", n > 0 ? list : "");
    unlink(backup);
    unlink(temp);

    /* Create crash state: backup+journal valid, target missing. ABI access
     * must recover before opening, hide the backup, and protect artifacts. */
    char crashdir[512];
    CHECK(make_case_dir(sd, "abi_crash", crashdir, sizeof(crashdir)),
          "make abi crash dir");
    char ctgt[512], csrc[512], cbak[512];
    test_snprintf(ctgt, sizeof(ctgt), "%s/doc.txt", crashdir);
    test_snprintf(csrc, sizeof(csrc), "%s/doc.tmp", crashdir);
    backup_path_for(ctgt, cbak, sizeof(cbak));
    CHECK(write_text(ctgt, "old-crash"), "seed crash old");
    CHECK(write_text(csrc, "new-crash"), "seed crash new");
    hook_ctx_t hctx = {"publish_rename", "restore_rename"};
    mos_storage_replace_test_hook_t hook;
    memset(&hook, 0, sizeof(hook));
    hook.ctx = &hctx;
    hook.inject = hook_inject;
    mos_storage_replace_set_test_hook(&hook);
    CHECK(mos_storage_replace_file(csrc, ctgt) == MOS_ERR_IO,
          "make ABI crash state");
    mos_storage_replace_set_test_hook(NULL);

    /* Owned artifact is protected/hidden while the journal is pending. */
    CHECK(mos_storage_replace_artifact_protected(cbak),
          "owned backup is protected");
    CHECK(mos_storage_replace_artifact_hidden(cbak),
          "owned backup is hidden");
    CHECK(mos_storage_replace_artifact_protected(ctgt) == false,
          "normal target is not a protected artifact");

    /* Access to target triggers recovery before access and sees old bytes;
     * opening the reserved backup path also recovers first and exposes
     * nothing. */
    void* cf_backup = api->file_open(NULL, "user/sr/abi_crash/.mosrep.doc.txt.backup",
                                     MOS_FILE_READ);
    CHECK(cf_backup == NULL, "owned backup not exposed through ABI open");
    if (cf_backup != NULL) {
        api->file_close(NULL, cf_backup);
    }
    /* The ABI open above recovered pending slots before returning: target now
     * has previous complete bytes and backup/journal are gone. */
    CHECK(file_equals(ctgt, "old-crash") && !path_exists(cbak) &&
              !any_slot_exists(sd),
          "recovery-before-access restored old bytes and cleaned artifacts");
    void* cf = api->file_open(NULL, "user/sr/abi_crash/doc.txt", MOS_FILE_READ);
    CHECK(cf != NULL, "crash target open after recovery");
    if (cf != NULL) {
        char buf[32];
        memset(buf, 0, sizeof(buf));
        int32_t got = api->file_read(NULL, cf, buf, sizeof(buf) - 1);
        CHECK(got == 9 && strcmp(buf, "old-crash") == 0,
              "recovered ABI read: %d '%s'", (int)got, buf);
        api->file_close(NULL, cf);
    }

    /* Host symlink escape under user area must be rejected. */
    char outside[512], linkdir[512];
    test_snprintf(outside, sizeof(outside), "%s/outside", sd);
    test_snprintf(linkdir, sizeof(linkdir), "%s/link", dir);
    CHECK(mos_mkdir_p(outside), "mkdir outside area");
    CHECK(symlink(outside, linkdir) == 0, "create symlink in user area");
    CHECK(api->file_open(NULL, "user/sr/abi/link/escape.txt",
                         MOS_FILE_WRITE | MOS_FILE_CREATE) == NULL,
          "symlink escape open rejected");
    char escaped[600];
    test_snprintf(escaped, sizeof(escaped), "%s/escape.txt", outside);
    CHECK(!path_exists(escaped), "symlink escape wrote nothing outside");
    CHECK(api->file_rename(NULL, rel_target, "user/sr/abi/link/renamed.txt") ==
              MOS_ERR_INVALID,
          "symlink escape rename rejected");
    CHECK(file_equals(target, "new-abi"), "rejected symlink rename untouched");
    unlink(linkdir);

    mos_abi_release_app();
    mos_host_set_fat_no_overwrite(false);
}

/* ------------------------------------------------------- concurrency */

typedef struct {
    const char* source;
    const char* target;
    mos_result_t rc;
} worker_arg_t;

static void* replace_worker(void* arg) {
    worker_arg_t* a = (worker_arg_t*)arg;
    a->rc = mos_storage_replace_file(a->source, a->target);
    return NULL;
}

static void test_concurrency(const char* sd) {
    mos_host_set_fat_no_overwrite(true);
    clear_slots(sd);
    char dir[512];
    CHECK(make_case_dir(sd, "concurrent", dir, sizeof(dir)),
          "make concurrency dir");

    char target[512], src_a[512], src_b[512], backup[512];
    test_snprintf(target, sizeof(target), "%s/same.txt", dir);
    test_snprintf(src_a, sizeof(src_a), "%s/same-a.tmp", dir);
    test_snprintf(src_b, sizeof(src_b), "%s/same-b.tmp", dir);
    backup_path_for(target, backup, sizeof(backup));

    for (int iter = 0; iter < 10; ++iter) {
        CHECK(write_text(target, "old-concurrent"), "seed concurrent old");
        CHECK(write_text(src_a, "value-A"), "seed concurrent A");
        CHECK(write_text(src_b, "value-B"), "seed concurrent B");
        worker_arg_t a = {src_a, target, MOS_ERR_IO};
        worker_arg_t b = {src_b, target, MOS_ERR_IO};
        pthread_t ta, tb;
        CHECK(pthread_create(&ta, NULL, replace_worker, &a) == 0,
              "spawn same-target A");
        CHECK(pthread_create(&tb, NULL, replace_worker, &b) == 0,
              "spawn same-target B");
        pthread_join(ta, NULL);
        pthread_join(tb, NULL);
        CHECK(a.rc == MOS_OK && b.rc == MOS_OK,
              "concurrent same-target results %d/%d", (int)a.rc, (int)b.rc);
        CHECK(file_equals(target, "value-A") ||
                  file_equals(target, "value-B"),
              "same-target final is complete A or B");
        CHECK(!path_exists(src_a) && !path_exists(src_b),
              "both sources consumed");
        CHECK(!path_exists(backup) && !any_slot_exists(sd),
              "same-target artifacts cleaned");
    }

    /* Different targets overlap cleanly. */
    char t1[512], t2[512], s1[512], s2[512];
    test_snprintf(t1, sizeof(t1), "%s/one.txt", dir);
    test_snprintf(t2, sizeof(t2), "%s/two.txt", dir);
    test_snprintf(s1, sizeof(s1), "%s/one.tmp", dir);
    test_snprintf(s2, sizeof(s2), "%s/two.tmp", dir);
    for (int iter = 0; iter < 10; ++iter) {
        CHECK(write_text(t1, "old-one") && write_text(t2, "old-two"),
              "seed different targets");
        CHECK(write_text(s1, "new-one") && write_text(s2, "new-two"),
              "seed different sources");
        worker_arg_t a = {s1, t1, MOS_ERR_IO};
        worker_arg_t b = {s2, t2, MOS_ERR_IO};
        pthread_t ta, tb;
        CHECK(pthread_create(&ta, NULL, replace_worker, &a) == 0,
              "spawn different A");
        CHECK(pthread_create(&tb, NULL, replace_worker, &b) == 0,
              "spawn different B");
        pthread_join(ta, NULL);
        pthread_join(tb, NULL);
        CHECK(a.rc == MOS_OK && b.rc == MOS_OK,
              "different-target results %d/%d", (int)a.rc, (int)b.rc);
        CHECK(file_equals(t1, "new-one") && file_equals(t2, "new-two"),
              "different-target final bytes");
        CHECK(!path_exists(s1) && !path_exists(s2) &&
                  !any_slot_exists(sd),
              "different-target artifacts cleaned");
    }
    mos_host_set_fat_no_overwrite(false);
}

int test_storage_replace(const char* sd) {
    mos_host_set_sd_root(sd);
    clear_test_base(sd);

    test_normal_fat(sd);
    test_missing_and_scope(sd);
    test_all_step_failures(sd);
    test_reserved_collisions(sd);
    test_abi_integration(sd);
    test_concurrency(sd);

    mos_storage_replace_set_test_hook(NULL);
    mos_host_set_fat_no_overwrite(false);
    clear_slots(sd);
    return s_failures;
}
