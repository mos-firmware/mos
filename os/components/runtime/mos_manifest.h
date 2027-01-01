#pragma once
/* manifest.json model shared by the registry and the package installer. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MOS_PERM_NET = 1u << 0,
    MOS_PERM_SHARED_STORAGE = 1u << 1,
    MOS_PERM_AUDIO = 1u << 2,
    MOS_PERM_POWER = 1u << 3,
    MOS_PERM_NOTIFY = 1u << 4,
    MOS_PERM_VIBRATE = 1u << 5,
    MOS_PERM_TASKS = 1u << 6,
    MOS_PERM_SECRETS = 1u << 7,   /* NVS secret store; proposed manifest permission */
    MOS_PERM_USER_READ = 1u << 8, /* metalio/e-ink/user: list + read */
    MOS_PERM_USER_WRITE = 1u << 9, /* metalio/e-ink/user: create/write/remove (implies read) */
    MOS_PERM_SD_READ = 1u << 10, /* whole SD card via "sd/": list + read only */
    MOS_PERM_MICROPHONE = 1u << 11, /* foreground mic capture + WAV (P1-04) */
};

typedef struct {
    char id[48];
    char name[96];
    char name_en[96];
    char description[96];
    char description_en[96];
    char version[16];
    char entry[96];
    char assets[32];
    uint32_t abi_version;
    uint32_t permissions;
    uint32_t intents; /* optional validated handler declarations (action bits) */
    bool has_size;
    int64_t size;
    bool has_sha256;
    char sha256[65];
} mos_manifest_t;

/* Parses and validates manifest text. 0 on success, negative on error. */
int mos_manifest_parse(const char* text, size_t len, mos_manifest_t* out,
                       char* err, size_t errlen);
/* Reads and parses a manifest file (bounded to MOS_RT_MAX_MANIFEST bytes). */
int mos_manifest_read(const char* path, mos_manifest_t* out, char* err, size_t errlen);

#ifdef __cplusplus
}
#endif
