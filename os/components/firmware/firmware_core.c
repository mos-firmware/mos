#include "firmware_core.h"
#include <stdlib.h>

static uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
bool fw_inspect(fw_read_fn read, void* ctx, uint32_t size, uint32_t max_size, bool host,
                fw_digest_fn digest, fw_image_t* out) {
    uint8_t head[24], sh[8], buf[1024], expected[32], hash[32];
    if (size < FW_SECTOR || size > max_size ||
        !read(ctx, 0, head, sizeof(head)) || head[0] != 0xe9 ||
        !head[1] || head[1] > 16 || head[12] != 0x20 || head[13] || head[23] != 1)
        return false;
    memset(out, 0, sizeof(*out));
    if (!read(ctx, MOS_FW_MARKER_OFFSET, &out->marker, sizeof(out->marker)) ||
        !mos_fw_device_matches(&out->marker, MOS_FW_DEVICE) ||
        (!strcmp(out->marker.id, MOS_FW_HOST_ID)) != host) return false;
    /* esp_app_desc_t starts at 0x20. Require descriptor magic and a terminated
     * version; this also rejects merged/full-flash images. */
    if (!read(ctx, 0x20, sh, 4) || le32(sh) != 0xabcd5432 ||
        !read(ctx, 0x30, out->version, 32) || !memchr(out->version, 0, 32)) return false;
    uint32_t pos = 24;
    uint8_t checksum = 0xef;
    for (unsigned i = 0; i < head[1]; ++i) {
        if (pos > size - 8 || !read(ctx, pos, sh, 8)) return false;
        uint32_t len = le32(sh + 4);
        pos += 8;
        if (len > size - pos || (i == 0 && len < 256 + sizeof(mos_fw_marker_t))) return false;
        while (len) {
            size_t n = len < sizeof(buf) ? len : sizeof(buf);
            if (!read(ctx, pos, buf, n)) return false;
            for (size_t j = 0; j < n; ++j) checksum ^= buf[j];
            pos += n;
            len -= n;
        }
    }
    uint32_t end = (pos + 16) & ~15u; /* checksum is final byte of 16-byte block */
    if (end + 32 != size || !read(ctx, end - 1, buf, 1) || buf[0] != checksum ||
        !read(ctx, end, expected, 32) || !digest(read, ctx, end, hash) ||
        memcmp(expected, hash, 32) || !digest(read, ctx, size, out->hash)) return false;
    out->size = size;
    return true;
}

bool fw_write(fw_read_fn source, void* ctx, const fw_image_t* image, uint32_t slot_size,
              fw_digest_fn digest, const fw_target_t* target) {
    uint8_t hash[32];
    /* Rehash before erasing anything. */
    if (!digest(source, ctx, image->size, hash) || memcmp(hash, image->hash, 32)) return false;
    uint8_t* buf = malloc(FW_SECTOR);
    uint8_t* head = malloc(FW_SECTOR);
    bool ok = buf && head && source(ctx, 0, head, FW_SECTOR);
    bool touched = false;
    /* Erase the bootable header first, even if a later erase is interrupted. */
    for (uint32_t pos = 0; ok && pos < slot_size; pos += FW_SECTOR) {
        touched = true;
        ok = target->erase(target->ctx, pos, FW_SECTOR);
    }
    for (uint32_t pos = FW_SECTOR; ok && pos < image->size;) {
        size_t n = image->size - pos;
        if (n > FW_SECTOR) n = FW_SECTOR;
        ok = source(ctx, pos, buf, n) && target->write(target->ctx, pos, buf, n);
        pos += n;
    }
    if (ok) ok = target->write(target->ctx, 0, head, FW_SECTOR);
    if (ok) ok = digest(target->read, target->ctx, image->size, hash) &&
                 !memcmp(hash, image->hash, 32) && target->verify(target->ctx);
    if (!ok && touched) (void)target->erase(target->ctx, 0, FW_SECTOR);
    free(head);
    free(buf);
    return ok;
}
