#pragma once
/* Internal runtime declarations for P1-08 safe replacement. */
#include "../../interfaces/mos_storage_replace.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create the runtime lock (idempotent; called from mos_abi_init on device). */
void mos_storage_replace_init(void);

/* If a previous recovery is pending, run the bounded slot scan; returns 0
 * when storage may be accessed, -1 when pending recovery failed. */
int mos_storage_replace_prepare_path(const char* full_path);

#if defined(MOS_RT_HOST) || defined(MOS_STORAGE_REPLACE_TEST_HOOKS)
typedef struct {
    void* ctx;
    /* Return nonzero to fail the named I/O/protocol step before it executes. */
    int (*inject)(void* ctx, const char* step, const char* path);
    /* If > 0, the single journal write is truncated to this many bytes so the
     * ordinary short-write check in production code rejects it. */
    int journal_write_limit;
} mos_storage_replace_test_hook_t;

void mos_storage_replace_set_test_hook(const mos_storage_replace_test_hook_t* hook);
#endif

#ifdef MOS_STORAGE_REPLACE_EMU_DIAG
/* Bounded diagnostic run on the real FAT/VFS wrapper paths in a fresh emulator
 * SD image: existing-destination replacement and inject/recover. Logs
 * "operation=storage_replace stage=emu_diag result=PASS|FAIL". Needs the
 * internal test hook (CMake enables both together). */
void mos_storage_replace_emulator_diag(void);
#endif

#ifdef __cplusplus
}
#endif
