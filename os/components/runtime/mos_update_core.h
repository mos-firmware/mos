#pragma once
/* Pure helpers for the Wi-Fi app updater (no I/O): the server's app list.
 *
 * tools/update-server.py serves /mos/apps.txt:
 *   mos-apps 1
 *   <id> <version> <size> <sha256> <id>.mospkg
 * One package per line. Anything malformed rejects the whole list, so a bad
 * server never half-updates the catalog. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_UPDATE_MAX_APPS 32
#define MOS_UPDATE_MAX_PACKAGE (1024u * 1024u) /* services/net response cap */
#define MOS_UPDATE_INDEX_MAX 8192

typedef struct {
    char id[48];
    char version[16];
    uint32_t size;
    char sha256[65];
    char file[64]; /* always "<id>.mospkg" */
} mos_update_entry_t;

/* Parses text[0..len). Returns the number of entries (0..cap), or -1 with
 * err set. */
int mos_update_parse_index(const char* text, size_t len, mos_update_entry_t* out, int cap,
                           char* err, size_t errlen);

/* /mos/firmware.txt: "mos-firmware 1", then zero or one line
 *   <elf sha256> <size> <file sha256> <tag> mos-wifi-<elf sha256[0..12)>.bin */
#define MOS_UPDATE_FW_MAX (8u * 1024u * 1024u)
typedef struct {
    char elf_sha256[65];  /* compared with the running mOS build */
    uint32_t size;
    char sha256[65];      /* whole file */
    char tag[33];         /* e.g. mOS-20261220-1038, shown to the user */
    char file[32];
} mos_update_firmware_t;

/* Returns 1 with *out filled, 0 when the server offers no firmware, -1 when
 * the text is malformed. */
int mos_update_parse_firmware(const char* text, size_t len, mos_update_firmware_t* out,
                              char* err, size_t errlen);

/* Discovery reply "mos-update 1 <port>": returns the port, or 0. */
int mos_update_parse_discovery(const char* text, size_t len);

#ifdef __cplusplus
}
#endif
