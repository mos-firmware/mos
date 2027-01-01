#pragma once
#include "mos_firmware_switch.h"
#include <stddef.h>

#define FW_SECTOR 4096u
#define FW_SLOT_SIZE 0x580000u
typedef bool (*fw_read_fn)(void*, uint32_t, void*, size_t);
typedef bool (*fw_digest_fn)(fw_read_fn, void*, uint32_t, uint8_t[32]);
typedef struct {
    uint32_t size;
    mos_fw_marker_t marker;
    char version[33];
    uint8_t hash[32];
} fw_image_t;
/* Strict unsigned ESP app image with appended SHA256. A marker is a
 * compatibility declaration, not a signature or a sandbox. max_size is the
 * destination slot's capacity. */
bool fw_inspect(fw_read_fn read, void* ctx, uint32_t size, uint32_t max_size, bool host,
                fw_digest_fn digest, fw_image_t* out);
typedef struct {
    void* ctx;
    bool (*erase)(void*, uint32_t, size_t);
    bool (*write)(void*, uint32_t, const void*, size_t);
    fw_read_fn read;
    bool (*verify)(void*); /* IDF verifier incl. chip revision/security checks */
} fw_target_t;
/* Source must be an immutable verified cache. Checks identity and readback;
 * invalidates sector zero after a failed verification. Never selects boot. */
bool fw_write(fw_read_fn source, void* ctx, const fw_image_t* image, uint32_t slot_size,
              fw_digest_fn digest, const fw_target_t* target);
