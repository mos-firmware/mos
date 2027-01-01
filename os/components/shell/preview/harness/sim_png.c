/* Minimal PNG writer: grayscale 1-bit, stored deflate. See sim_png.h. */
#include "sim_png.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t crc_table[256];
static bool crc_ready;

static void crc_init(void) {
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        crc_table[n] = c;
    }
    crc_ready = true;
}

static uint32_t crc32_buf(uint32_t crc, const uint8_t* data, size_t len) {
    if (!crc_ready) {
        crc_init();
    }
    crc = crc ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc = crc_table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint32_t adler32_buf(const uint8_t* data, size_t len) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

static void put_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static bool write_chunk(FILE* f, const char type[4], const uint8_t* data, size_t len) {
    uint8_t head[8];
    put_be32(head, (uint32_t)len);
    memcpy(head + 4, type, 4);
    if (fwrite(head, 1, 8, f) != 8) {
        return false;
    }
    if (len > 0 && fwrite(data, 1, len, f) != len) {
        return false;
    }
    uint8_t crcbuf[4];
    uint32_t crc = crc32_buf(0, (const uint8_t*)type, 4);
    if (len > 0) {
        crc = crc32_buf(crc, data, len);
    }
    put_be32(crcbuf, crc);
    return fwrite(crcbuf, 1, 4, f) == 4;
}

/* zlib stream with stored blocks; returns bytes written to out. */
static size_t deflate_stored(const uint8_t* src, size_t len, uint8_t* out) {
    size_t at = 0;
    out[at++] = 0x78; /* CMF: deflate, 32K window */
    out[at++] = 0x01; /* FLG: no dictionary, fastest, checksum ok */

    size_t left = len;
    const uint8_t* p = src;
    do {
        size_t block = left > 65535 ? 65535 : left;
        out[at++] = (uint8_t)(left == block ? 1 : 0); /* BFINAL, BTYPE=00 */
        out[at++] = (uint8_t)(block & 0xFF);
        out[at++] = (uint8_t)(block >> 8);
        out[at++] = (uint8_t)(~block & 0xFF);
        out[at++] = (uint8_t)((~block >> 8) & 0xFF);
        if (block > 0) {
            memcpy(out + at, p, block);
            at += block;
        }
        p += block;
        left -= block;
    } while (left > 0);

    put_be32(out + at, adler32_buf(src, len));
    at += 4;
    return at;
}

bool sim_png_write_i1(const char* path, const uint8_t* bits, int32_t width, int32_t height,
                      int32_t stride) {
    if (path == NULL || bits == NULL || width <= 0 || height <= 0 || stride <= 0) {
        return false;
    }

    size_t raw_len = (size_t)height * ((size_t)stride + 1);
    uint8_t* raw = (uint8_t*)malloc(raw_len);
    if (raw == NULL) {
        return false;
    }
    for (int32_t y = 0; y < height; ++y) {
        uint8_t* row = raw + (size_t)y * ((size_t)stride + 1);
        row[0] = 0; /* filter: none */
        memcpy(row + 1, bits + (size_t)y * (size_t)stride, (size_t)stride);
    }

    /* worst case: 2 (zlib) + 5 bytes per 64K block + raw + 4 (adler) */
    size_t bound = raw_len + (raw_len / 65535 + 1) * 5 + 6;
    uint8_t* z = (uint8_t*)malloc(bound);
    if (z == NULL) {
        free(raw);
        return false;
    }
    size_t zlen = deflate_stored(raw, raw_len, z);
    free(raw);

    FILE* f = fopen(path, "wb");
    if (f == NULL) {
        free(z);
        return false;
    }
    static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    bool ok = fwrite(signature, 1, 8, f) == 8;

    uint8_t ihdr[13];
    put_be32(ihdr + 0, (uint32_t)width);
    put_be32(ihdr + 4, (uint32_t)height);
    ihdr[8] = 1;  /* bit depth */
    ihdr[9] = 0;  /* grayscale */
    ihdr[10] = 0; /* deflate */
    ihdr[11] = 0; /* filter method */
    ihdr[12] = 0; /* no interlace */
    ok = ok && write_chunk(f, "IHDR", ihdr, sizeof(ihdr));
    ok = ok && write_chunk(f, "IDAT", z, zlen);
    ok = ok && write_chunk(f, "IEND", NULL, 0);
    free(z);

    if (fclose(f) != 0) {
        ok = false;
    }
    return ok;
}
