/* ZIP central-directory reader for .mospkg. Writes are hardware-independent;
 * inflate uses the ROM tinfl on the device and zlib in host tests. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mos_hash.h"
#include "mos_rt.h"
#include "mos_zip.h"

#ifdef MOS_RT_HOST
#include <zlib.h>
#else
#include "miniz.h"
#endif

#define ZIP_EOCD_SIG 0x06054b50u
#define ZIP_CENTRAL_SIG 0x02014b50u
#define ZIP_LOCAL_SIG 0x04034b50u
#define ZIP_MAX_NAME 160
#define ZIP_MAX_ENTRY (16u * 1024u * 1024u)

typedef struct {
    char name[ZIP_MAX_NAME];
    uint32_t comp_size;
    uint32_t size;
    uint32_t crc;
    uint32_t header_offset;
    uint16_t method;
    uint16_t flags;
} zip_entry_t;

struct mos_zip {
    FILE* file;
    zip_entry_t* entries;
    int count;
};

static uint16_t rd16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void set_err(char* err, size_t errlen, const char* message) {
    if (err != NULL && errlen > 0) {
        snprintf(err, errlen, "%s", message);
    }
}

static bool name_valid(const char* name) {
    size_t len = strlen(name);
    if (len == 0 || len >= ZIP_MAX_NAME) {
        return false;
    }
    if (name[0] == '/' || name[0] == '\\') {
        return false;
    }
    if (name[len - 1] == '/') {
        --len; /* explicit directory entry */
        if (len == 0) {
            return false;
        }
    }
    const char* segment = name;
    for (size_t i = 0; i <= len; ++i) {
        char c = name[i];
        if (c == '/' || c == '\0') {
            size_t seg = (size_t)(&name[i] - segment);
            if (seg == 0) {
                return false;
            }
            if ((seg == 1 && segment[0] == '.') ||
                (seg == 2 && segment[0] == '.' && segment[1] == '.')) {
                return false;
            }
            segment = &name[i + 1];
            continue;
        }
        if (c == '\\' || c == ':' || (unsigned char)c < 0x20) {
            return false;
        }
    }
    return true;
}

int mos_zip_open(const char* path, mos_zip_t** out, char* err, size_t errlen) {
    if (path == NULL || out == NULL) {
        set_err(err, errlen, "bad zip path");
        return -1;
    }
    *out = NULL;
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        set_err(err, errlen, "cannot open package");
        return -1;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        set_err(err, errlen, "cannot seek package");
        return -1;
    }
    long length = ftell(file);
    if (length < 22 || length > (long)(64u * 1024u * 1024u)) {
        fclose(file);
        set_err(err, errlen, "package size is invalid");
        return -1;
    }
    size_t tail = (size_t)length < 65557 ? (size_t)length : 65557;
    uint8_t* buffer = (uint8_t*)mos_rt_alloc(tail);
    if (buffer == NULL) {
        fclose(file);
        set_err(err, errlen, "no memory for package directory");
        return -1;
    }
    if (fseek(file, length - (long)tail, SEEK_SET) != 0 ||
        fread(buffer, 1, tail, file) != tail) {
        mos_rt_free(buffer);
        fclose(file);
        set_err(err, errlen, "cannot read package directory");
        return -1;
    }
    long eocd = -1;
    for (size_t pos = tail - 22 + 1; pos-- > 0;) {
        if (rd32(buffer + pos) == ZIP_EOCD_SIG) {
            eocd = (long)pos;
            break;
        }
    }
    if (eocd < 0) {
        mos_rt_free(buffer);
        fclose(file);
        set_err(err, errlen, "not a zip archive (no end record)");
        return -1;
    }
    const uint8_t* e = buffer + eocd;
    uint16_t disk = rd16(e + 4);
    uint16_t cd_disk = rd16(e + 6);
    uint16_t entries_disk = rd16(e + 8);
    uint16_t entries = rd16(e + 10);
    uint32_t cd_size = rd32(e + 12);
    uint32_t cd_offset = rd32(e + 16);
    mos_rt_free(buffer);
    if (disk != 0 || cd_disk != 0 || entries_disk != entries) {
        fclose(file);
        set_err(err, errlen, "multi-disk archives are not supported");
        return -1;
    }
    if (entries == 0xFFFF || cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu) {
        fclose(file);
        set_err(err, errlen, "zip64 packages are not supported");
        return -1;
    }
    if (entries == 0 || entries > MOS_RT_MAX_ZIP_ENTRIES) {
        fclose(file);
        set_err(err, errlen, "package entry count is invalid");
        return -1;
    }
    if ((uint64_t)cd_offset + cd_size > (uint64_t)length) {
        fclose(file);
        set_err(err, errlen, "package directory is out of range");
        return -1;
    }
    uint8_t* cd = (uint8_t*)mos_rt_alloc(cd_size);
    if (cd == NULL) {
        fclose(file);
        set_err(err, errlen, "no memory for package directory");
        return -1;
    }
    if (fseek(file, (long)cd_offset, SEEK_SET) != 0 ||
        fread(cd, 1, cd_size, file) != cd_size) {
        mos_rt_free(cd);
        fclose(file);
        set_err(err, errlen, "cannot read package directory");
        return -1;
    }
    zip_entry_t* table = (zip_entry_t*)calloc(1, sizeof(zip_entry_t) * entries);
    mos_zip_t* zip = (mos_zip_t*)calloc(1, sizeof(mos_zip_t));
    if (table == NULL || zip == NULL) {
        free(table);
        free(zip);
        mos_rt_free(cd);
        fclose(file);
        set_err(err, errlen, "no memory for package entries");
        return -1;
    }
    size_t pos = 0;
    int count = 0;
    for (int i = 0; i < entries; ++i) {
        if (pos + 46 > cd_size || rd32(cd + pos) != ZIP_CENTRAL_SIG) {
            set_err(err, errlen, "corrupt package directory");
            goto fail;
        }
        zip_entry_t* entry = &table[i];
        entry->flags = rd16(cd + pos + 8);
        entry->method = rd16(cd + pos + 10);
        entry->crc = rd32(cd + pos + 16);
        entry->comp_size = rd32(cd + pos + 20);
        entry->size = rd32(cd + pos + 24);
        uint16_t name_len = rd16(cd + pos + 28);
        uint16_t extra_len = rd16(cd + pos + 30);
        uint16_t comment_len = rd16(cd + pos + 32);
        entry->header_offset = rd32(cd + pos + 42);
        if (name_len == 0 || name_len >= ZIP_MAX_NAME ||
            pos + 46 + name_len > cd_size) {
            set_err(err, errlen, "corrupt entry name");
            goto fail;
        }
        memcpy(entry->name, cd + pos + 46, name_len);
        entry->name[name_len] = '\0';
        if (entry->comp_size == 0xFFFFFFFFu || entry->size == 0xFFFFFFFFu) {
            set_err(err, errlen, "zip64 entries are not supported");
            goto fail;
        }
        if (!name_valid(entry->name)) {
            set_err(err, errlen, "package contains an unsafe path");
            goto fail;
        }
        if (entry->flags & 0x0001) {
            set_err(err, errlen, "encrypted packages are not supported");
            goto fail;
        }
        if (entry->method != 0 && entry->method != 8) {
            set_err(err, errlen, "unsupported compression method");
            goto fail;
        }
        if (entry->size > ZIP_MAX_ENTRY || entry->comp_size > ZIP_MAX_ENTRY) {
            set_err(err, errlen, "package entry is too large");
            goto fail;
        }
        if ((uint64_t)entry->header_offset + 30 > (uint64_t)length) {
            set_err(err, errlen, "entry header is out of range");
            goto fail;
        }
        pos += 46 + name_len + extra_len + comment_len;
        ++count;
    }
    mos_rt_free(cd);
    zip->file = file;
    zip->entries = table;
    zip->count = count;
    *out = zip;
    return 0;

fail:
    free(table);
    free(zip);
    mos_rt_free(cd);
    fclose(file);
    return -1;
}

void mos_zip_close(mos_zip_t* zip) {
    if (zip == NULL) {
        return;
    }
    if (zip->file != NULL) {
        fclose(zip->file);
    }
    free(zip->entries);
    free(zip);
}

int mos_zip_count(const mos_zip_t* zip) {
    return zip != NULL ? zip->count : 0;
}

const char* mos_zip_name(const mos_zip_t* zip, int index) {
    if (zip == NULL || index < 0 || index >= zip->count) {
        return NULL;
    }
    return zip->entries[index].name;
}

uint32_t mos_zip_size(const mos_zip_t* zip, int index) {
    if (zip == NULL || index < 0 || index >= zip->count) {
        return 0;
    }
    return zip->entries[index].size;
}

int mos_zip_find(const mos_zip_t* zip, const char* name) {
    if (zip == NULL || name == NULL) {
        return -1;
    }
    for (int i = 0; i < zip->count; ++i) {
        if (strcmp(zip->entries[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static bool inflate_entry(const uint8_t* src, size_t src_len, uint8_t* dst,
                          size_t dst_len) {
#ifdef MOS_RT_HOST
    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) {
        return false;
    }
    stream.next_in = (Bytef*)src;
    stream.avail_in = (uInt)src_len;
    stream.next_out = dst;
    stream.avail_out = (uInt)dst_len;
    int rc = inflate(&stream, Z_FINISH);
    bool ok = rc == Z_STREAM_END && stream.total_out == dst_len;
    inflateEnd(&stream);
    return ok;
#else
    size_t got = tinfl_decompress_mem_to_mem(dst, dst_len, src, src_len, 0);
    return got == dst_len;
#endif
}

int mos_zip_read(mos_zip_t* zip, int index, void* buf, size_t cap, char* err,
                 size_t errlen) {
    if (zip == NULL || index < 0 || index >= zip->count || buf == NULL) {
        set_err(err, errlen, "bad entry");
        return -1;
    }
    zip_entry_t* entry = &zip->entries[index];
    if (entry->size > cap) {
        set_err(err, errlen, "entry does not fit the buffer");
        return -1;
    }
    uint8_t header[30];
    if (fseek(zip->file, (long)entry->header_offset, SEEK_SET) != 0 ||
        fread(header, 1, sizeof(header), zip->file) != sizeof(header) ||
        rd32(header) != ZIP_LOCAL_SIG) {
        set_err(err, errlen, "corrupt entry header");
        return -1;
    }
    uint16_t name_len = rd16(header + 26);
    uint16_t extra_len = rd16(header + 28);
    long data_offset = (long)entry->header_offset + 30 + name_len + extra_len;
    if (data_offset < 0) {
        set_err(err, errlen, "corrupt entry offset");
        return -1;
    }
    uint8_t* src = (uint8_t*)mos_rt_alloc(entry->comp_size ? entry->comp_size : 1);
    if (src == NULL) {
        set_err(err, errlen, "no memory for entry");
        return -1;
    }
    if (fseek(zip->file, data_offset, SEEK_SET) != 0 ||
        (entry->comp_size > 0 &&
         fread(src, 1, entry->comp_size, zip->file) != entry->comp_size)) {
        mos_rt_free(src);
        set_err(err, errlen, "truncated entry data");
        return -1;
    }
    bool ok = false;
    if (entry->method == 0) {
        ok = entry->comp_size == entry->size;
        if (ok && entry->size > 0) {
            memcpy(buf, src, entry->size);
        }
    } else {
        ok = entry->comp_size > 0 &&
             inflate_entry(src, entry->comp_size, (uint8_t*)buf, entry->size);
    }
    mos_rt_free(src);
    if (!ok) {
        set_err(err, errlen, "entry decompression failed");
        return -1;
    }
    if (entry->size > 0 && mos_crc32_buf(buf, entry->size) != entry->crc) {
        set_err(err, errlen, "entry checksum mismatch");
        return -1;
    }
    return (int)entry->size;
}
