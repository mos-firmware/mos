#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* OS-only service. Worker owns files/flash; start only from an idle shell.
 * Paths are basenames under /sdcard/firmwares. No app ABI access. */
typedef enum {
    MOS_FIRMWARE_INSTALL, MOS_FIRMWARE_UPDATE_HOST, MOS_FIRMWARE_RESTORE,
    MOS_FIRMWARE_REMOVE, MOS_FIRMWARE_LAUNCH
} mos_firmware_action_t;
typedef struct {
    bool enabled, busy, installed, pending;
    char name[32], id[24], version[33], source[96], message[160];
    uint32_t size, slot;
    /* Current stage, measured bytes completed/total; not an estimated timer. */
    char stage[48];
    uint32_t completed, total;
    uint8_t percent; /* Monotonic overall work progress; 100 only on success. */
} mos_firmware_status_t;
/* Stage text while an mOS update waits to restart into the recovery app
 * (about 3 s): the shell draws its hand-off screen on seeing it. */
#define MOS_FIRMWARE_STAGE_HANDOFF "Restarting to install mOS"
void mos_firmware_init(void);
/* Called only once the shell has reached ready. Accepts the new mOS image
 * before allowing restoration over the previous host. */
void mos_firmware_boot_ready(void);
/* After a Wi-Fi mOS update the new build is on trial: the shell calls this
 * once it has run 30 s past start-up, which keeps it. Three starts without it
 * and the previous mOS is put back. No-op when nothing is on trial. */
void mos_firmware_confirm_boot(void);
/* True once, on the first start after such a rollback. */
bool mos_firmware_take_rollback_notice(void);
void mos_firmware_status(mos_firmware_status_t* out);
bool mos_firmware_busy(void);
bool mos_firmware_start(mos_firmware_action_t action, const char* basename);
/* Reader + writer profile (partitions/mos-triple.csv). The calls above address
 * the reader role, which is the only role in the peer profile. A writer needs
 * mos_firmware_roles() == 2. UPDATE_HOST is not role-specific: any role value
 * starts it, and it hands off to the factory-slot recovery app. */
typedef enum { MOS_FIRMWARE_ROLE_READER, MOS_FIRMWARE_ROLE_WRITER } mos_firmware_role_t;
int mos_firmware_roles(void); /* 0 unsupported table, 1 peer, 2 reader + writer */
void mos_firmware_role_status(mos_firmware_role_t role, mos_firmware_status_t* out);
bool mos_firmware_role_start(mos_firmware_role_t role, mos_firmware_action_t action,
                             const char* basename);
/* Bounded listing; no card access during a worker or USB handoff. */
int mos_firmware_sources(char names[][96], int cap);
#ifdef __cplusplus
}
#endif
