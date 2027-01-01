#pragma once
/* Partition-table profiles the firmware host accepts. Pure data, no IDF, so the
 * host tests exercise the same classifier the device runs. Any other table fails
 * closed: flash writes stay disabled. */
#include <stdbool.h>
#include <stdint.h>

#define FW_MAX_ROLES 2u
typedef enum { FW_LAYOUT_NONE, FW_LAYOUT_PEER, FW_LAYOUT_TRIPLE } fw_layout_kind_t;
typedef struct { uint32_t address, size; } fw_part_t;
typedef struct {
    fw_part_t ota[3];   /* ota_0..ota_2, indexed by subtype - 0x10 */
    bool has_ota[3];
    unsigned ota_count; /* every OTA-subtype app partition, known or not */
    bool has_font, has_factory;
    fw_part_t font, factory;
} fw_table_t;
typedef struct {
    fw_layout_kind_t kind;
    unsigned roles;                 /* firmware slots usable by mOS */
    fw_part_t slot[FW_MAX_ROLES];   /* role 0 = reader, role 1 = writer */
} fw_layout_t;

/* Peer profile (os/partitions/mos-host.csv): two equal slots, mOS in one. */
#define FW_PEER_SLOT 0x580000u
/* Triple profile (os/partitions/mos-triple.csv): mOS always runs from ota_0;
 * a factory-slot updater/recovery app is the only writer of ota_0. */
#define FW_TRIPLE_MOS 0x480000u
#define FW_TRIPLE_READER 0x5a0000u
#define FW_TRIPLE_WRITER 0x500000u
#define FW_TRIPLE_RECOVERY 0x0c0000u
/* Marker id of the factory-slot updater. It carries the usual MOSWITCH marker so
 * the host can identify it, but is never a valid hosted firmware or mOS update. */
#define MOS_FW_RECOVERY_ID "mos-recovery"

/* Pending mOS update: NVS blob "hostupd" in namespace "mos_fw", written by mOS
 * and consumed by the recovery app. The image is the saved copy at
 * <SD>/metalio/e-ink/firmwares/<lowercase hex hash>.bin. */
#define FW_HOSTUPD_KEY "hostupd"
typedef struct { uint32_t format, size; uint8_t hash[32]; } fw_hostupd_t;

static inline bool fw_part_is(fw_part_t p, uint32_t address, uint32_t size) {
    return p.address == address && p.size == size;
}
static inline fw_layout_t fw_layout_classify(const fw_table_t* t, uint32_t running) {
    fw_layout_t out = { FW_LAYOUT_NONE, 0, {{0, 0}, {0, 0}} };
    if (t->ota_count == 2 && t->has_ota[0] && t->has_ota[1] && !t->has_ota[2] &&
        !t->has_factory && t->has_font &&
        fw_part_is(t->ota[0], 0x10000, FW_PEER_SLOT) &&
        fw_part_is(t->ota[1], 0x590000, FW_PEER_SLOT) &&
        fw_part_is(t->font, 0xb10000, 0x4e0000)) {
        if (running == t->ota[0].address) out.slot[0] = t->ota[1];
        else if (running == t->ota[1].address) out.slot[0] = t->ota[0];
        else return out;
        out.kind = FW_LAYOUT_PEER;
        out.roles = 1;
    } else if (t->ota_count == 3 && t->has_ota[0] && t->has_ota[1] && t->has_ota[2] &&
               !t->has_font && t->has_factory &&
               fw_part_is(t->ota[0], 0x10000, FW_TRIPLE_MOS) &&
               fw_part_is(t->ota[1], 0x490000, FW_TRIPLE_READER) &&
               fw_part_is(t->ota[2], 0xa30000, FW_TRIPLE_WRITER) &&
               fw_part_is(t->factory, 0xf30000, FW_TRIPLE_RECOVERY) &&
               running == 0x10000) {
        out.kind = FW_LAYOUT_TRIPLE;
        out.roles = 2;
        out.slot[0] = t->ota[1];
        out.slot[1] = t->ota[2];
    }
    return out;
}
