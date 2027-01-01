#pragma once
/* SHA-256 and CRC-32 used by package verification. */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mos_sha256 mos_sha256_t;

mos_sha256_t* mos_sha256_new(void);
void mos_sha256_free(mos_sha256_t* ctx);
void mos_sha256_update(mos_sha256_t* ctx, const void* data, size_t len);
void mos_sha256_final(mos_sha256_t* ctx, uint8_t out[32]);
void mos_sha256_hex(const uint8_t digest[32], char out[65]);

uint32_t mos_crc32_buf(const void* data, size_t len);

#ifdef __cplusplus
}
#endif
