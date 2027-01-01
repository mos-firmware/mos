/* `.mosdict` v1 format reader: header validation, indexed block search,
 * bounded record decoding (raw DEFLATE via zlib) and payload extraction.
 * All offsets and lengths from the file are checked before use; no allocation
 * is proportional to an untrusted header count or length. */
#include "dictionary_format.h"

#include <errno.h>
#include <string.h>

#include <zlib.h>

#define DICT_MAGIC "MOSDICT1"

static uint16_t rd16le(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t prefix_key(const uint8_t* word, size_t len) {
    uint32_t key = 0;
    for (size_t i = 0; i < 4; ++i) {
        const uint32_t b = (i < len) ? word[i] : 0u;
        key = (key << 8) | b;
    }
    return key;
}

/* ------------------------------------------------------------ byte reads -- */

static bool backend_read(dict_backend_t* b, uint32_t offset, void* dst, size_t len,
                         mos_dictionary_status_t* err) {
    if (len == 0) {
        return true;
    }
    if ((uint64_t)offset > b->size ||
        (uint64_t)len > (uint64_t)b->size - (uint64_t)offset) {
        *err = MOS_DICTIONARY_CORRUPT;
        return false;
    }
    if (b->is_memory) {
        if (b->memory == NULL) {
            *err = MOS_DICTIONARY_CORRUPT;
            return false;
        }
        memcpy(dst, b->memory + offset, len);
        return true;
    }
    if (b->file == NULL) {
        *err = MOS_DICTIONARY_ERROR;
        return false;
    }
    if (b->file_pos != offset) {
        if (fseek(b->file, (long)offset, SEEK_SET) != 0) {
            b->file_pos = UINT32_MAX;
            *err = MOS_DICTIONARY_ERROR;
            return false;
        }
        b->file_pos = offset;
    }
    const size_t got = fread(dst, 1, len, b->file);
    if (got != len) {
        b->file_pos = UINT32_MAX;
        *err = ferror(b->file) ? MOS_DICTIONARY_ERROR : MOS_DICTIONARY_CORRUPT;
        clearerr(b->file);
        return false;
    }
    b->file_pos = offset + (uint32_t)len;
    return true;
}

/* ---------------------------------------------------------------- header -- */

static mos_dictionary_status_t parse_header(dict_backend_t* b) {
    if (b->size < DICT_HEADER_SIZE) {
        return MOS_DICTIONARY_CORRUPT;
    }
    uint8_t raw[DICT_HEADER_SIZE];
    mos_dictionary_status_t err = MOS_DICTIONARY_ERROR;
    if (!backend_read(b, 0, raw, sizeof raw, &err)) {
        return err;
    }
    if (memcmp(raw, DICT_MAGIC, 8) != 0) {
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    const uint16_t version = rd16le(raw + 8);
    const uint8_t source = raw[10];
    const uint8_t reserved = raw[11];
    const uint32_t count = rd32le(raw + 12);
    const uint32_t block_count = rd32le(raw + 16);
    const uint32_t block_table_offset = rd32le(raw + 20);
    const uint32_t index_offset = rd32le(raw + 24);
    const uint32_t index_size = rd32le(raw + 28);
    const uint32_t data_offset = rd32le(raw + 32);
    const uint32_t file_size = rd32le(raw + 36);
    const uint16_t stride = rd16le(raw + 40);
    const uint16_t reserved2 = rd16le(raw + 42);

    if ((uint32_t)version != DICT_FORMAT_VERSION) {
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    if (source != 1 && source != 2) {
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    if (reserved != 0 || reserved2 != 0) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (stride == 0) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if ((uint32_t)stride > DICT_MAX_BLOCK_STRIDE) {
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    if (count == 0u) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (count > DICT_MAX_ENTRIES) {
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    if (file_size > DICT_MAX_FILE_BYTES) {
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    if (file_size != b->size) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (block_table_offset != DICT_HEADER_SIZE) {
        return MOS_DICTIONARY_CORRUPT;
    }
    const uint64_t expected_blocks =
        ((uint64_t)count + (uint64_t)stride - 1u) / (uint64_t)stride;
    if ((uint64_t)block_count != expected_blocks) {
        return MOS_DICTIONARY_CORRUPT;
    }
    const uint64_t expected_index_offset =
        (uint64_t)DICT_HEADER_SIZE + (uint64_t)block_count * DICT_BLOCK_RECORD_SIZE;
    if ((uint64_t)index_offset != expected_index_offset) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (index_size == 0u) {
        return MOS_DICTIONARY_CORRUPT;
    }
    const uint64_t expected_data_offset = (uint64_t)index_offset + index_size;
    if (expected_data_offset != (uint64_t)data_offset) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if ((uint64_t)data_offset + DICT_ENTRY_HEADER_SIZE > (uint64_t)file_size) {
        return MOS_DICTIONARY_CORRUPT;
    }

    b->hdr.version = version;
    b->hdr.source = source;
    b->hdr.count = count;
    b->hdr.block_count = block_count;
    b->hdr.block_table_offset = block_table_offset;
    b->hdr.index_offset = index_offset;
    b->hdr.index_size = index_size;
    b->hdr.data_offset = data_offset;
    b->hdr.file_size = file_size;
    b->hdr.block_stride = stride;
    return MOS_DICTIONARY_OK;
}

mos_dictionary_status_t dict_backend_open_file(dict_backend_t* b, const char* path) {
    if (b == NULL) {
        return MOS_DICTIONARY_INVALID_ARGUMENT;
    }
    memset(b, 0, sizeof *b);
    b->file_pos = UINT32_MAX;
    if (path == NULL || path[0] == '\0') {
        return MOS_DICTIONARY_MISSING;
    }
    errno = 0;
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        if (errno == ENOENT || errno == ENOTDIR || errno == ENODEV) {
            return MOS_DICTIONARY_MISSING;
        }
        return MOS_DICTIONARY_ERROR;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return MOS_DICTIONARY_ERROR;
    }
    const long end = ftell(f);
    if (end < 0) {
        fclose(f);
        return MOS_DICTIONARY_ERROR;
    }
    if ((uint64_t)end > (uint64_t)DICT_MAX_FILE_BYTES) {
        fclose(f);
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return MOS_DICTIONARY_ERROR;
    }
    b->is_memory = false;
    b->file = f;
    b->memory = NULL;
    b->size = (uint32_t)end;
    b->file_pos = 0;
    const mos_dictionary_status_t st = parse_header(b);
    if (st != MOS_DICTIONARY_OK) {
        fclose(f);
        b->file = NULL;
        b->size = 0;
        return st;
    }
    return MOS_DICTIONARY_OK;
}

mos_dictionary_status_t dict_backend_open_memory(dict_backend_t* b, const uint8_t* data,
                                                 size_t len) {
    if (b == NULL) {
        return MOS_DICTIONARY_INVALID_ARGUMENT;
    }
    memset(b, 0, sizeof *b);
    b->file_pos = UINT32_MAX;
    if (data == NULL) {
        return MOS_DICTIONARY_MISSING;
    }
    if (len > (size_t)DICT_MAX_FILE_BYTES) {
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    if (len < DICT_HEADER_SIZE) {
        return MOS_DICTIONARY_CORRUPT;
    }
    b->is_memory = true;
    b->file = NULL;
    b->memory = data;
    b->size = (uint32_t)len;
    return parse_header(b);
}

void dict_backend_close(dict_backend_t* b) {
    if (b == NULL) {
        return;
    }
    if (!b->is_memory && b->file != NULL) {
        fclose(b->file);
    }
    memset(b, 0, sizeof *b);
    b->file_pos = UINT32_MAX;
}

void dict_result_clear_payload(mos_dictionary_result_t* result) {
    if (result == NULL) {
        return;
    }
    result->source = 0;
    result->truncated = false;
    result->meaning_count = 0;
    memset(result->meanings, 0, sizeof result->meanings);
}

/* ------------------------------------------------------ index/block table -- */

static mos_dictionary_status_t read_block_entry(dict_backend_t* b, uint32_t block_idx,
                                                uint32_t* key, uint32_t* index_off) {
    if (block_idx >= b->hdr.block_count) {
        return MOS_DICTIONARY_CORRUPT;
    }
    const uint64_t pos =
        (uint64_t)b->hdr.block_table_offset + (uint64_t)block_idx * DICT_BLOCK_RECORD_SIZE;
    if (pos + DICT_BLOCK_RECORD_SIZE > (uint64_t)b->hdr.index_offset) {
        return MOS_DICTIONARY_CORRUPT;
    }
    uint8_t raw[DICT_BLOCK_RECORD_SIZE];
    mos_dictionary_status_t err = MOS_DICTIONARY_ERROR;
    if (!backend_read(b, (uint32_t)pos, raw, sizeof raw, &err)) {
        return err;
    }
    *key = rd32le(raw);
    *index_off = rd32le(raw + 4);
    if (*index_off < b->hdr.index_offset || *index_off >= b->hdr.data_offset) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (block_idx == 0u && *index_off != b->hdr.index_offset) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (block_idx > 0u && *index_off <= b->hdr.index_offset) {
        return MOS_DICTIONARY_CORRUPT;
    }
    return MOS_DICTIONARY_OK;
}

static mos_dictionary_status_t read_block_first_word(dict_backend_t* b, uint32_t block_idx,
                                                     char* word, size_t* word_len_out) {
    uint32_t key = 0;
    uint32_t off = 0;
    mos_dictionary_status_t st = read_block_entry(b, block_idx, &key, &off);
    if (st != MOS_DICTIONARY_OK) {
        return st;
    }
    if ((uint64_t)off + 6 > (uint64_t)b->hdr.data_offset) {
        return MOS_DICTIONARY_CORRUPT;
    }
    uint8_t rec[6];
    mos_dictionary_status_t err = MOS_DICTIONARY_ERROR;
    if (!backend_read(b, off, rec, sizeof rec, &err)) {
        return err;
    }
    const uint8_t shared = rec[0];
    const uint8_t suffix_len = rec[1];
    if (shared != 0 || suffix_len == 0 ||
        (uint32_t)suffix_len > DICT_FORMAT_MAX_WORD) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if ((uint64_t)off + 6 + (uint64_t)suffix_len > (uint64_t)b->hdr.data_offset) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (!backend_read(b, (uint32_t)(off + 6), (uint8_t*)word, suffix_len, &err)) {
        return err;
    }
    word[suffix_len] = '\0';
    if (prefix_key((const uint8_t*)word, suffix_len) != key) {
        return MOS_DICTIONARY_CORRUPT;
    }
    const uint32_t rec_off = rd32le(rec + 2);
    if (rec_off < b->hdr.data_offset ||
        (uint64_t)rec_off + DICT_ENTRY_HEADER_SIZE > (uint64_t)b->hdr.file_size) {
        return MOS_DICTIONARY_CORRUPT;
    }
    *word_len_out = suffix_len;
    return MOS_DICTIONARY_OK;
}

static int compare_word(const char* a, size_t alen, const char* b, size_t blen) {
    const size_t n = alen < blen ? alen : blen;
    const int c = memcmp(a, b, n);
    if (c != 0) {
        return c;
    }
    if (alen < blen) {
        return -1;
    }
    if (alen > blen) {
        return 1;
    }
    return 0;
}

/* ----------------------------------------------------------- payload text -- */

static void copy_capped_utf8(char* dst, size_t cap, const uint8_t* src, size_t len,
                             bool* truncated) {
    size_t copy = len <= cap ? len : cap;
    if (len > cap) {
        if (copy < len && (src[copy] & 0xC0u) == 0x80u) {
            while (copy > 0u && (src[copy - 1u] & 0xC0u) == 0x80u) {
                --copy;
            }
            if (copy > 0u) {
                --copy;
            }
        }
        *truncated = true;
    }
    if (copy > 0u) {
        memcpy(dst, src, copy);
    }
    dst[copy] = '\0';
}

static mos_dictionary_status_t parse_payload(dict_backend_t* b, const uint8_t* p, size_t len,
                                             mos_dictionary_result_t* result) {
    if (len < 2) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (p[0] != 1) {
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    const uint8_t meaning_count = p[1];
    if (meaning_count == 0) {
        return MOS_DICTIONARY_CORRUPT;
    }
    size_t at = 2;
    bool truncated = false;
    uint8_t stored_meanings = 0;
    for (uint32_t m = 0; m < (uint32_t)meaning_count; ++m) {
        if (at >= len) {
            return MOS_DICTIONARY_CORRUPT;
        }
        const uint8_t pos_len = p[at++];
        if (pos_len == 0 || (uint32_t)pos_len > DICT_FORMAT_MAX_POS) {
            return MOS_DICTIONARY_CORRUPT;
        }
        if ((size_t)pos_len > len - at) {
            return MOS_DICTIONARY_CORRUPT;
        }
        const uint8_t* pos = p + at;
        if (memchr(pos, 0, pos_len) != NULL) {
            return MOS_DICTIONARY_CORRUPT;
        }
        at += pos_len;
        if (at >= len) {
            return MOS_DICTIONARY_CORRUPT;
        }
        const uint8_t def_count = p[at++];
        if (def_count == 0) {
            return MOS_DICTIONARY_CORRUPT;
        }
        const bool store_meaning = m < MOS_DICTIONARY_MAX_MEANINGS;
        mos_dictionary_meaning_t* out_meaning = NULL;
        if (store_meaning) {
            out_meaning = &result->meanings[m];
            memcpy(out_meaning->part_of_speech, pos, pos_len);
            out_meaning->part_of_speech[pos_len] = '\0';
            out_meaning->definition_count = 0;
        } else {
            truncated = true;
        }
        for (uint32_t d = 0; d < (uint32_t)def_count; ++d) {
            if (len - at < 2) {
                return MOS_DICTIONARY_CORRUPT;
            }
            const uint16_t def_len = rd16le(p + at);
            at += 2;
            if ((size_t)def_len > len - at) {
                return MOS_DICTIONARY_CORRUPT;
            }
            const uint8_t* def = p + at;
            if (memchr(def, 0, def_len) != NULL) {
                return MOS_DICTIONARY_CORRUPT;
            }
            at += def_len;
            if (len - at < 2) {
                return MOS_DICTIONARY_CORRUPT;
            }
            const uint16_t ex_len = rd16le(p + at);
            at += 2;
            if ((size_t)ex_len > len - at) {
                return MOS_DICTIONARY_CORRUPT;
            }
            const uint8_t* ex = p + at;
            if (memchr(ex, 0, ex_len) != NULL) {
                return MOS_DICTIONARY_CORRUPT;
            }
            at += ex_len;
            if (store_meaning && d < MOS_DICTIONARY_MAX_DEFINITIONS_PER_MEANING) {
                mos_dictionary_definition_t* od = &out_meaning->definitions[d];
                copy_capped_utf8(od->text, MOS_DICTIONARY_MAX_DEFINITION_BYTES, def, def_len,
                                 &od->text_truncated);
                copy_capped_utf8(od->example, MOS_DICTIONARY_MAX_EXAMPLE_BYTES, ex, ex_len,
                                 &od->example_truncated);
                truncated = truncated || od->text_truncated || od->example_truncated;
                out_meaning->definition_count++;
            } else {
                truncated = true;
            }
        }
        if (store_meaning) {
            stored_meanings = (uint8_t)(m + 1);
        }
    }
    if (at != len) {
        return MOS_DICTIONARY_CORRUPT;
    }
    result->source = b->hdr.source;
    result->meaning_count = stored_meanings;
    result->truncated = truncated;
    return MOS_DICTIONARY_OK;
}

/* ------------------------------------------------------------ entry/block -- */

static mos_dictionary_status_t lookup_entry(dict_backend_t* b, dict_workspace_t* ws,
                                            uint32_t record_offset,
                                            mos_dictionary_result_t* result) {
    if ((uint64_t)record_offset + DICT_ENTRY_HEADER_SIZE > (uint64_t)b->hdr.file_size) {
        return MOS_DICTIONARY_CORRUPT;
    }
    uint8_t eh[DICT_ENTRY_HEADER_SIZE];
    mos_dictionary_status_t err = MOS_DICTIONARY_ERROR;
    if (!backend_read(b, record_offset, eh, sizeof eh, &err)) {
        return err;
    }
    const uint16_t codec = rd16le(eh);
    const uint16_t reserved = rd16le(eh + 2);
    const uint32_t raw_len = rd32le(eh + 4);
    const uint32_t data_len = rd32le(eh + 8);
    if (reserved != 0) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (codec > 1) {
        return MOS_DICTIONARY_UNSUPPORTED;
    }
    if (raw_len < 2u || raw_len > DICT_FORMAT_MAX_RAW) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (data_len == 0u || data_len > DICT_FORMAT_MAX_DATA) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (codec == 0 && data_len != raw_len) {
        return MOS_DICTIONARY_CORRUPT;
    }
    const uint64_t data_start = (uint64_t)record_offset + DICT_ENTRY_HEADER_SIZE;
    if (data_start + (uint64_t)data_len > (uint64_t)b->hdr.file_size) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (codec == 0) {
        if (!backend_read(b, (uint32_t)data_start, ws->raw, data_len, &err)) {
            return err;
        }
    } else {
        if (!backend_read(b, (uint32_t)data_start, ws->compressed, data_len, &err)) {
            return err;
        }
        z_stream zs;
        memset(&zs, 0, sizeof zs);
        zs.next_in = ws->compressed;
        zs.avail_in = (uInt)data_len;
        zs.next_out = ws->raw;
        zs.avail_out = (uInt)raw_len;
        int rc = inflateInit2(&zs, -15);
        if (rc != Z_OK) {
            return rc == Z_MEM_ERROR ? MOS_DICTIONARY_RESOURCE : MOS_DICTIONARY_ERROR;
        }
        rc = inflate(&zs, Z_FINISH);
        const uLong total_out = zs.total_out;
        const uLong total_in = zs.total_in;
        (void)inflateEnd(&zs);
        if (rc == Z_MEM_ERROR) {
            return MOS_DICTIONARY_RESOURCE;
        }
        if (rc != Z_STREAM_END) {
            return MOS_DICTIONARY_CORRUPT;
        }
        if (total_out != (uLong)raw_len || total_in != (uLong)data_len) {
            return MOS_DICTIONARY_CORRUPT;
        }
    }
    return parse_payload(b, ws->raw, raw_len, result);
}

mos_dictionary_status_t dict_lookup(dict_backend_t* backend, dict_workspace_t* workspace,
                                    const char* word, size_t word_len,
                                    mos_dictionary_result_t* result) {
    if (backend == NULL || workspace == NULL || word == NULL || result == NULL) {
        return MOS_DICTIONARY_ERROR;
    }
    dict_result_clear_payload(result);
    if (word_len == 0u || word_len > DICT_FORMAT_MAX_WORD) {
        return MOS_DICTIONARY_CORRUPT;
    }

    /* Upper_bound over block first words: finds the last block whose first
     * headword is <= the query. Only O(log block_count) small probes are read. */
    uint32_t lo = 0;
    uint32_t hi = backend->hdr.block_count;
    char probe[DICT_FORMAT_MAX_WORD + 1];
    size_t probe_len = 0;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        const mos_dictionary_status_t st =
            read_block_first_word(backend, mid, probe, &probe_len);
        if (st != MOS_DICTIONARY_OK) {
            return st;
        }
        if (compare_word(probe, probe_len, word, word_len) <= 0) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo == 0u) {
        result->source = backend->hdr.source;
        return MOS_DICTIONARY_NOT_FOUND;
    }
    const uint32_t block = lo - 1u;

    /* Confirm the selected boundary and that the next block starts after the
     * query; catches unsorted/corrupt block tables touched by this lookup. */
    mos_dictionary_status_t st = read_block_first_word(backend, block, probe, &probe_len);
    if (st != MOS_DICTIONARY_OK) {
        return st;
    }
    if (compare_word(probe, probe_len, word, word_len) > 0) {
        return MOS_DICTIONARY_CORRUPT;
    }
    if (lo < backend->hdr.block_count) {
        st = read_block_first_word(backend, lo, probe, &probe_len);
        if (st != MOS_DICTIONARY_OK) {
            return st;
        }
        if (compare_word(probe, probe_len, word, word_len) <= 0) {
            return MOS_DICTIONARY_CORRUPT;
        }
    }

    uint32_t block_key = 0;
    uint32_t block_index_start = 0;
    st = read_block_entry(backend, block, &block_key, &block_index_start);
    if (st != MOS_DICTIONARY_OK) {
        return st;
    }
    const uint64_t first_index = (uint64_t)block * backend->hdr.block_stride;
    if (first_index >= backend->hdr.count) {
        return MOS_DICTIONARY_CORRUPT;
    }
    const uint64_t remain = (uint64_t)backend->hdr.count - first_index;
    const uint32_t entries = remain < (uint64_t)backend->hdr.block_stride
                                 ? (uint32_t)remain
                                 : (uint32_t)backend->hdr.block_stride;

    char prev[DICT_FORMAT_MAX_WORD + 1];
    size_t prev_len = 0;
    prev[0] = '\0';
    uint32_t cur = block_index_start;
    bool found = false;
    uint32_t found_offset = 0;
    for (uint32_t i = 0; i < entries; ++i) {
        if ((uint64_t)cur + 6u > (uint64_t)backend->hdr.data_offset) {
            return MOS_DICTIONARY_CORRUPT;
        }
        uint8_t ih[6];
        if (!backend_read(backend, cur, ih, sizeof ih, &st)) {
            return st;
        }
        const uint8_t shared = ih[0];
        const uint8_t suffix_len = ih[1];
        if (i == 0u) {
            if (shared != 0) {
                return MOS_DICTIONARY_CORRUPT;
            }
        } else if ((size_t)shared > prev_len) {
            return MOS_DICTIONARY_CORRUPT;
        }
        if (suffix_len == 0 || (uint32_t)suffix_len > DICT_FORMAT_MAX_WORD ||
            (size_t)shared + (size_t)suffix_len > DICT_FORMAT_MAX_WORD) {
            return MOS_DICTIONARY_CORRUPT;
        }
        if ((uint64_t)cur + 6u + (uint64_t)suffix_len > (uint64_t)backend->hdr.data_offset) {
            return MOS_DICTIONARY_CORRUPT;
        }
        char wordbuf[DICT_FORMAT_MAX_WORD + 1];
        if (shared != 0) {
            memcpy(wordbuf, prev, shared);
        }
        if (!backend_read(backend, cur + 6u, (uint8_t*)(wordbuf + shared), suffix_len, &st)) {
            return st;
        }
        const size_t wlen = (size_t)shared + suffix_len;
        wordbuf[wlen] = '\0';
        if (i > 0u && compare_word(wordbuf, wlen, prev, prev_len) <= 0) {
            return MOS_DICTIONARY_CORRUPT;
        }
        const uint32_t rec_off = rd32le(ih + 2);
        if (rec_off < backend->hdr.data_offset ||
            (uint64_t)rec_off + DICT_ENTRY_HEADER_SIZE > (uint64_t)backend->hdr.file_size) {
            return MOS_DICTIONARY_CORRUPT;
        }
        const int cmp = compare_word(wordbuf, wlen, word, word_len);
        if (cmp == 0) {
            found = true;
            found_offset = rec_off;
            break;
        }
        if (cmp > 0) {
            result->source = backend->hdr.source;
            return MOS_DICTIONARY_NOT_FOUND;
        }
        memcpy(prev, wordbuf, wlen);
        prev[wlen] = '\0';
        prev_len = wlen;
        cur = (uint32_t)((uint64_t)cur + 6u + suffix_len);
    }
    if (!found) {
        uint32_t expected_end = backend->hdr.data_offset;
        if (block + 1u < backend->hdr.block_count) {
            uint32_t next_key = 0;
            uint32_t next_off = 0;
            st = read_block_entry(backend, block + 1u, &next_key, &next_off);
            if (st != MOS_DICTIONARY_OK) {
                return st;
            }
            if (next_off <= block_index_start) {
                return MOS_DICTIONARY_CORRUPT;
            }
            expected_end = next_off;
        }
        if (cur != expected_end) {
            return MOS_DICTIONARY_CORRUPT;
        }
        result->source = backend->hdr.source;
        return MOS_DICTIONARY_NOT_FOUND;
    }
    st = lookup_entry(backend, workspace, found_offset, result);
    if (st != MOS_DICTIONARY_OK) {
        dict_result_clear_payload(result);
    }
    return st;
}
