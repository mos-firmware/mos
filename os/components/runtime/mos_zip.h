#pragma once
/* Minimal ZIP reader for .mospkg (stored + deflate entries, no zip64). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mos_zip mos_zip_t;

int mos_zip_open(const char* path, mos_zip_t** out, char* err, size_t errlen);
void mos_zip_close(mos_zip_t* zip);
int mos_zip_count(const mos_zip_t* zip);
const char* mos_zip_name(const mos_zip_t* zip, int index);
uint32_t mos_zip_size(const mos_zip_t* zip, int index);
int mos_zip_find(const mos_zip_t* zip, const char* name);
/* Decompresses entry `index` into buf (cap bytes). Returns size or negative. */
int mos_zip_read(mos_zip_t* zip, int index, void* buf, size_t cap, char* err,
                 size_t errlen);

#ifdef __cplusplus
}
#endif
