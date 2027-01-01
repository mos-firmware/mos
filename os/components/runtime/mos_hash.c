/* SHA-256 (mbedtls on the device) and CRC-32 (ROM on the device). */
#include <stdlib.h>
#include <string.h>

#include "mos_hash.h"

#ifdef MOS_RT_HOST

/* Standalone SHA-256 for host tests; the device uses mbedtls. */
typedef struct {
    uint32_t state[8];
    uint64_t bits;
    uint8_t block[64];
    size_t used;
} host_sha256_t;

struct mos_sha256 {
    host_sha256_t impl;
};

static uint32_t ror32(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

static void sha_transform(host_sha256_t* ctx, const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
        0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
        0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
        0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
        0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) | block[i * 4 + 3];
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2],
             d = ctx->state[3], e = ctx->state[4], f = ctx->state[5],
             g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + k[i] + w[i];
        uint32_t s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

mos_sha256_t* mos_sha256_new(void) {
    mos_sha256_t* ctx = (mos_sha256_t*)calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        return NULL;
    }
    static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(ctx->impl.state, init, sizeof(init));
    return ctx;
}

void mos_sha256_free(mos_sha256_t* ctx) {
    free(ctx);
}

void mos_sha256_update(mos_sha256_t* ctx, const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    while (len > 0) {
        size_t take = 64 - ctx->impl.used;
        if (take > len) {
            take = len;
        }
        memcpy(ctx->impl.block + ctx->impl.used, p, take);
        ctx->impl.used += take;
        ctx->impl.bits += (uint64_t)take * 8;
        p += take;
        len -= take;
        if (ctx->impl.used == 64) {
            sha_transform(&ctx->impl, ctx->impl.block);
            ctx->impl.used = 0;
        }
    }
}

void mos_sha256_final(mos_sha256_t* ctx, uint8_t out[32]) {
    uint64_t bits = ctx->impl.bits;
    uint8_t pad = 0x80;
    mos_sha256_update(ctx, &pad, 1);
    uint8_t zero = 0;
    while (ctx->impl.used != 56) {
        mos_sha256_update(ctx, &zero, 1);
    }
    uint8_t length[8];
    for (int i = 0; i < 8; ++i) {
        length[7 - i] = (uint8_t)(bits >> (i * 8));
    }
    mos_sha256_update(ctx, length, 8);
    for (int i = 0; i < 8; ++i) {
        out[i * 4] = (uint8_t)(ctx->impl.state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx->impl.state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx->impl.state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)ctx->impl.state[i];
    }
}

uint32_t mos_crc32_buf(const void* data, size_t len) {
    /* zlib-compatible CRC-32, computed bitwise to avoid a host dependency. */
    const uint8_t* p = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (int bit = 0; bit < 8; ++bit) {
            uint32_t mask = (crc & 1u) ? 0xEDB88320u : 0u;
            crc = (crc >> 1) ^ mask;
        }
    }
    return ~crc;
}

#else /* !MOS_RT_HOST */

#include "esp_rom_crc.h"
#include "psa/crypto.h"

#include "mos_rt.h"

struct mos_sha256 {
    psa_hash_operation_t op;
};

static bool s_psa_ready;

static bool ensure_psa(void) {
    if (s_psa_ready) {
        return true;
    }
    if (psa_crypto_init() != PSA_SUCCESS) {
        RT_LOGE("operation=hash stage=psa_init result=failed");
        return false;
    }
    s_psa_ready = true;
    return true;
}

mos_sha256_t* mos_sha256_new(void) {
    if (!ensure_psa()) {
        return NULL;
    }
    mos_sha256_t* sha = (mos_sha256_t*)mos_rt_alloc(sizeof(*sha));
    if (sha == NULL) {
        return NULL;
    }
    sha->op = psa_hash_operation_init();
    if (psa_hash_setup(&sha->op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        mos_rt_free(sha);
        return NULL;
    }
    return sha;
}

void mos_sha256_free(mos_sha256_t* ctx) {
    if (ctx == NULL) {
        return;
    }
    psa_hash_abort(&ctx->op);
    mos_rt_free(ctx);
}

void mos_sha256_update(mos_sha256_t* ctx, const void* data, size_t len) {
    if (ctx != NULL && len > 0) {
        psa_hash_update(&ctx->op, (const uint8_t*)data, len);
    }
}

void mos_sha256_final(mos_sha256_t* ctx, uint8_t out[32]) {
    if (ctx == NULL) {
        return;
    }
    size_t produced = 0;
    if (psa_hash_finish(&ctx->op, out, 32, &produced) != PSA_SUCCESS ||
        produced != 32) {
        RT_LOGE("operation=hash stage=finish result=failed");
    }
}

uint32_t mos_crc32_buf(const void* data, size_t len) {
    /* The ROM helper already applies ~ at entry and exit (see esp_rom_crc.h:
     * "we had added a `~` at the beginning and the end"), and its initial value
     * is 0 for the first call. Inverting here as well made every package fail
     * its entry checksum on device while the host path was fine. */
    return esp_rom_crc32_le(0, (const uint8_t*)data, len);
}

#endif

void mos_sha256_hex(const uint8_t digest[32], char out[65]) {
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        out[i * 2] = kHex[digest[i] >> 4];
        out[i * 2 + 1] = kHex[digest[i] & 0x0F];
    }
    out[64] = '\0';
}
