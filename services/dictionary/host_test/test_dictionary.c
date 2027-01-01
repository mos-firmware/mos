/* Host tests for services/dictionary (plain cc + system zlib/pthreads).
 * Exercises the real public service and the real .mosdict format:
 *  - supplied licensed seed format/header consistency and seed lookups
 *  - case/leading-trailing punctuation normalization, misses, unsupported
 *  - shared-file preference, corrupt/missing/unreadable/card-loss fallback
 *  - malformed/truncated header, block table, index, block/record, deflate,
 *    payload and oversized/overflow cases (no writes by the service)
 *  - result caps/truncation, copy lifetime, repeated queries, concurrency,
 *    error cleanup and bounded snapshot size.
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <zlib.h>

#include "mos_dictionary.h"

#define TEST_HEADER_SIZE 44u
#define TEST_BLOCK_RECORD_SIZE 8u
#define TEST_ENTRY_HEADER_SIZE 12u
#define TEST_MAX_WORD 63u
#define TEST_MAX_RAW 6144u
#define TEST_MAX_DATA 6144u
#define TEST_STD_STRIDE 256u

_Static_assert(sizeof(mos_dictionary_result_t) <= 16384u,
               "result snapshot must stay bounded");

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                           \
    do {                                                                      \
        ++g_checks;                                                           \
        if (!(cond)) {                                                        \
            ++g_failures;                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                     \
    } while (0)

/* ------------------------------------------------------------- utilities -- */

static uint16_t rd16le(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void wr16le(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static bool write_file(const char* path, const uint8_t* data, size_t len) {
    FILE* f = fopen(path, "wb");
    if (f == NULL) {
        return false;
    }
    bool ok = (len == 0) || (fwrite(data, 1, len, f) == len);
    if (fclose(f) != 0) {
        ok = false;
    }
    return ok;
}

static uint8_t* read_file_alloc(const char* path, size_t* out_len) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    const long end = ftell(f);
    if (end < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t* data = (uint8_t*)malloc((size_t)end + 1u);
    if (data == NULL) {
        fclose(f);
        return NULL;
    }
    const size_t got = fread(data, 1, (size_t)end, f);
    fclose(f);
    if (got != (size_t)end) {
        free(data);
        return NULL;
    }
    *out_len = (size_t)end;
    return data;
}

static bool mkdir_p(const char* path) {
    char tmp[1024];
    const size_t len = strlen(path);
    if (len == 0 || len >= sizeof tmp) {
        return false;
    }
    memcpy(tmp, path, len + 1u);
    for (char* p = tmp + 1; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static bool ensure_parent_dir(const char* path) {
    char tmp[1024];
    const size_t len = strlen(path);
    if (len == 0 || len >= sizeof tmp) {
        return false;
    }
    memcpy(tmp, path, len + 1u);
    char* slash = strrchr(tmp, '/');
    if (slash == NULL) {
        return false;
    }
    *slash = '\0';
    return mkdir_p(tmp);
}

static bool make_shared_path(const char* root, char* out, size_t cap) {
    const int n = snprintf(out, cap, "%s/metalio/e-ink/shared/dictionary/mosdict.bin", root);
    return n > 0 && (size_t)n < cap;
}

/* --------------------------------------------------- .mosdict test builder -- */

static uint32_t prefix_key(const uint8_t* word, size_t len) {
    uint32_t key = 0;
    for (size_t i = 0; i < 4; ++i) {
        const uint32_t b = (i < len) ? word[i] : 0u;
        key = (key << 8) | b;
    }
    return key;
}

static size_t common_prefix(const char* a, size_t alen, const char* b, size_t blen) {
    size_t limit = alen < blen ? alen : blen;
    if (limit > 255u) {
        limit = 255u;
    }
    size_t i = 0;
    while (i < limit && a[i] == b[i]) {
        ++i;
    }
    return i;
}

static bool put_bytes(uint8_t* out, size_t cap, size_t* at, const void* src, size_t n) {
    if (*at > cap || n > cap - *at) {
        return false;
    }
    if (n > 0) {
        memcpy(out + *at, src, n);
    }
    *at += n;
    return true;
}

static bool put_u8(uint8_t* out, size_t cap, size_t* at, uint8_t v) {
    return put_bytes(out, cap, at, &v, 1);
}

static bool put_u16(uint8_t* out, size_t cap, size_t* at, uint16_t v) {
    uint8_t b[2];
    wr16le(b, v);
    return put_bytes(out, cap, at, b, sizeof b);
}

static bool put_u32(uint8_t* out, size_t cap, size_t* at, uint32_t v) {
    uint8_t b[4];
    wr32le(b, v);
    return put_bytes(out, cap, at, b, sizeof b);
}

static bool encode_payload_one(const char* pos, const char* def, const char* example,
                               uint8_t* out, size_t cap, size_t* out_len) {
    const size_t pos_len = strlen(pos);
    const size_t def_len = strlen(def);
    const size_t ex_len = strlen(example);
    if (pos_len == 0 || pos_len > 255 || def_len > 0xFFFFu || ex_len > 0xFFFFu) {
        return false;
    }
    size_t at = 0;
    bool ok = put_u8(out, cap, &at, 1) && put_u8(out, cap, &at, 1) &&
              put_u8(out, cap, &at, (uint8_t)pos_len) &&
              put_bytes(out, cap, &at, pos, pos_len) && put_u8(out, cap, &at, 1) &&
              put_u16(out, cap, &at, (uint16_t)def_len) &&
              put_bytes(out, cap, &at, def, def_len) &&
              put_u16(out, cap, &at, (uint16_t)ex_len) &&
              put_bytes(out, cap, &at, example, ex_len);
    if (ok) {
        *out_len = at;
    }
    return ok;
}

static bool raw_deflate(const uint8_t* in, size_t in_len, uint8_t* out, size_t out_cap,
                        size_t* out_len) {
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (deflateInit2(&zs, 9, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return false;
    }
    zs.next_in = (Bytef*)(uintptr_t)in;
    zs.avail_in = (uInt)in_len;
    zs.next_out = out;
    zs.avail_out = (uInt)out_cap;
    const int rc = deflate(&zs, Z_FINISH);
    const size_t produced = (size_t)zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) {
        return false;
    }
    *out_len = produced;
    return true;
}

static bool make_record(const uint8_t* payload, size_t raw_len, bool allow_compress,
                        uint8_t* out, size_t cap, size_t* out_len) {
    if (raw_len == 0 || raw_len > TEST_MAX_RAW) {
        return false;
    }
    uint8_t compressed[TEST_MAX_DATA + 64];
    size_t compressed_len = 0;
    bool use_compressed = false;
    if (allow_compress &&
        raw_deflate(payload, raw_len, compressed, sizeof compressed, &compressed_len) &&
        compressed_len < raw_len && compressed_len <= TEST_MAX_DATA) {
        use_compressed = true;
    }
    const uint8_t* data = use_compressed ? compressed : payload;
    const size_t data_len = use_compressed ? compressed_len : raw_len;
    if (data_len == 0 || data_len > TEST_MAX_DATA) {
        return false;
    }
    size_t at = 0;
    const bool ok = put_u16(out, cap, &at, use_compressed ? 1u : 0u) &&
                    put_u16(out, cap, &at, 0u) && put_u32(out, cap, &at, (uint32_t)raw_len) &&
                    put_u32(out, cap, &at, (uint32_t)data_len) &&
                    put_bytes(out, cap, &at, data, data_len);
    if (ok) {
        *out_len = at;
    }
    return ok;
}

typedef struct {
    const char* word;
    uint8_t* record;
    size_t record_len;
} test_entry_t;

static uint8_t* build_file_from_entries(const test_entry_t* entries, size_t count,
                                        uint16_t stride, size_t* out_size) {
    if (entries == NULL || count == 0 || stride == 0 || count > 2000000u) {
        return NULL;
    }
    for (size_t i = 0; i < count; ++i) {
        const size_t wlen = strlen(entries[i].word);
        if (wlen == 0 || wlen > TEST_MAX_WORD || entries[i].record == NULL ||
            entries[i].record_len < TEST_ENTRY_HEADER_SIZE) {
            return NULL;
        }
        if (i > 0 && strcmp(entries[i - 1].word, entries[i].word) >= 0) {
            return NULL;
        }
    }
    const uint32_t block_count = (uint32_t)((count + stride - 1u) / stride);
    const size_t index_offset =
        TEST_HEADER_SIZE + (size_t)block_count * TEST_BLOCK_RECORD_SIZE;
    size_t index_size = 0;
    char prev[TEST_MAX_WORD + 1];
    size_t prev_len = 0;
    prev[0] = '\0';
    for (size_t i = 0; i < count; ++i) {
        if ((i % stride) == 0) {
            prev[0] = '\0';
            prev_len = 0;
        }
        const char* word = entries[i].word;
        const size_t wlen = strlen(word);
        const size_t shared = common_prefix(prev, prev_len, word, wlen);
        index_size += 6u + (wlen - shared);
        memcpy(prev, word, wlen + 1u);
        prev_len = wlen;
    }
    const size_t data_offset = index_offset + index_size;
    size_t file_size = data_offset;
    for (size_t i = 0; i < count; ++i) {
        file_size += entries[i].record_len;
    }
    if (file_size > 0xFFFFFFFFu || file_size > (128u * 1024u * 1024u)) {
        return NULL;
    }
    uint8_t* file = (uint8_t*)calloc(1, file_size);
    uint32_t* offsets = (uint32_t*)malloc(count * sizeof(uint32_t));
    if (file == NULL || offsets == NULL) {
        free(file);
        free(offsets);
        return NULL;
    }
    size_t rec_at = data_offset;
    for (size_t i = 0; i < count; ++i) {
        offsets[i] = (uint32_t)rec_at;
        rec_at += entries[i].record_len;
    }

    memcpy(file, "MOSDICT1", 8);
    wr16le(file + 8, 1u); /* version */
    file[10] = 1u;       /* source WordNet */
    file[11] = 0u;
    wr32le(file + 12, (uint32_t)count);
    wr32le(file + 16, block_count);
    wr32le(file + 20, TEST_HEADER_SIZE);
    wr32le(file + 24, (uint32_t)index_offset);
    wr32le(file + 28, (uint32_t)index_size);
    wr32le(file + 32, (uint32_t)data_offset);
    wr32le(file + 36, (uint32_t)file_size);
    wr16le(file + 40, stride);
    wr16le(file + 42, 0u);

    size_t index_at = index_offset;
    prev[0] = '\0';
    prev_len = 0;
    for (size_t i = 0; i < count; ++i) {
        const char* word = entries[i].word;
        const size_t wlen = strlen(word);
        if ((i % stride) == 0) {
            prev[0] = '\0';
            prev_len = 0;
            const size_t block = i / stride;
            const size_t entry_at = TEST_HEADER_SIZE + block * TEST_BLOCK_RECORD_SIZE;
            wr32le(file + entry_at, prefix_key((const uint8_t*)word, wlen));
            wr32le(file + entry_at + 4u, (uint32_t)index_at);
        }
        const size_t shared = common_prefix(prev, prev_len, word, wlen);
        const size_t suffix_len = wlen - shared;
        file[index_at] = (uint8_t)shared;
        file[index_at + 1u] = (uint8_t)suffix_len;
        wr32le(file + index_at + 2u, offsets[i]);
        memcpy(file + index_at + 6u, word + shared, suffix_len);
        index_at += 6u + suffix_len;
        memcpy(prev, word, wlen + 1u);
        prev_len = wlen;
    }
    for (size_t i = 0; i < count; ++i) {
        memcpy(file + offsets[i], entries[i].record, entries[i].record_len);
    }
    free(offsets);
    if (out_size != NULL) {
        *out_size = file_size;
    }
    return file;
}

static test_entry_t build_simple_entry(const char* word, const char* pos, const char* def,
                                       const char* example, bool allow_compress) {
    test_entry_t entry;
    memset(&entry, 0, sizeof entry);
    uint8_t payload[TEST_MAX_RAW + 64];
    size_t payload_len = 0;
    if (!encode_payload_one(pos, def, example, payload, TEST_MAX_RAW, &payload_len)) {
        return entry;
    }
    uint8_t record[TEST_MAX_RAW + 128];
    size_t record_len = 0;
    if (!make_record(payload, payload_len, allow_compress, record, sizeof record, &record_len)) {
        return entry;
    }
    entry.record = (uint8_t*)malloc(record_len);
    if (entry.record == NULL) {
        return entry;
    }
    memcpy(entry.record, record, record_len);
    entry.word = word;
    entry.record_len = record_len;
    return entry;
}

static void free_entries(test_entry_t* entries, size_t count) {
    if (entries == NULL) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        free(entries[i].record);
        entries[i].record = NULL;
    }
}

static uint8_t* build_single_file_payload(const char* word, const uint8_t* payload,
                                          size_t payload_len, bool allow_compress,
                                          size_t* out_size) {
    uint8_t record[TEST_MAX_RAW + 256];
    size_t record_len = 0;
    if (!make_record(payload, payload_len, allow_compress, record, sizeof record, &record_len)) {
        return NULL;
    }
    test_entry_t entry;
    entry.word = word;
    entry.record = record;
    entry.record_len = record_len;
    return build_file_from_entries(&entry, 1, (uint16_t)TEST_STD_STRIDE, out_size);
}

static uint8_t* build_single_file_simple(const char* word, const char* pos, const char* def,
                                         const char* example, bool allow_compress,
                                         size_t* out_size) {
    uint8_t payload[TEST_MAX_RAW + 64];
    size_t payload_len = 0;
    if (!encode_payload_one(pos, def, example, payload, TEST_MAX_RAW, &payload_len)) {
        return NULL;
    }
    return build_single_file_payload(word, payload, payload_len, allow_compress, out_size);
}

/* --------------------------------------------------------------- helpers -- */

static const char* find_def_text(const mos_dictionary_result_t* r) {
    if (r == NULL || r->meaning_count == 0) {
        return "";
    }
    for (uint8_t m = 0; m < r->meaning_count; ++m) {
        if (r->meanings[m].definition_count > 0) {
            return r->meanings[m].definitions[0].text;
        }
    }
    return "";
}

/* ------------------------------------------------------------ real seed --- */

static void test_real_seed(const char* seed_path) {
    size_t file_size = 0;
    uint8_t* seed = read_file_alloc(seed_path, &file_size);
    CHECK(seed != NULL);
    CHECK(file_size >= TEST_HEADER_SIZE);
    if (seed == NULL || file_size < TEST_HEADER_SIZE) {
        free(seed);
        return;
    }
    CHECK(memcmp(seed, "MOSDICT1", 8) == 0);
    CHECK(rd16le(seed + 8) == 1);
    CHECK(seed[10] == 1);
    CHECK(seed[11] == 0);
    const uint32_t count = rd32le(seed + 12);
    const uint32_t block_count = rd32le(seed + 16);
    const uint32_t block_table_offset = rd32le(seed + 20);
    const uint32_t index_offset = rd32le(seed + 24);
    const uint32_t index_size = rd32le(seed + 28);
    const uint32_t data_offset = rd32le(seed + 32);
    const uint32_t header_file_size = rd32le(seed + 36);
    const uint16_t stride = rd16le(seed + 40);
    CHECK(rd16le(seed + 42) == 0);
    CHECK(count > 0 && count <= 2000000u);
    CHECK(stride > 0 && stride <= 1024);
    CHECK(block_count ==
          (uint32_t)(((uint64_t)count + (uint64_t)stride - 1u) / (uint64_t)stride));
    CHECK(block_table_offset == TEST_HEADER_SIZE);
    CHECK(index_offset == TEST_HEADER_SIZE + (uint64_t)block_count * TEST_BLOCK_RECORD_SIZE);
    CHECK(index_size > 0);
    CHECK(data_offset == (uint64_t)index_offset + index_size);
    CHECK(header_file_size == file_size);
    CHECK((uint64_t)data_offset + TEST_ENTRY_HEADER_SIZE <= file_size);
    free(seed);

    CHECK(mos_dictionary_set_paths("", seed_path) == 0);

    const char* known[] = {"dog", "person", "zero"};
    for (size_t i = 0; i < sizeof known / sizeof known[0]; ++i) {
        mos_dictionary_result_t* r = NULL;
        const mos_dictionary_status_t st = mos_dictionary_lookup(known[i], &r);
        CHECK(st == MOS_DICTIONARY_OK);
        CHECK(r != NULL);
        if (r != NULL) {
            CHECK(r->status == MOS_DICTIONARY_OK);
            CHECK(r->layer == MOS_DICTIONARY_LAYER_SEED);
            CHECK(r->fell_back);
            CHECK(r->shared_status == MOS_DICTIONARY_MISSING);
            CHECK(r->seed_status == MOS_DICTIONARY_OK);
            CHECK(r->source == 1);
            CHECK(strcmp(r->word, known[i]) == 0);
            CHECK(r->meaning_count >= 1 &&
                  (uint32_t)r->meaning_count <= MOS_DICTIONARY_MAX_MEANINGS);
            CHECK(r->meanings[0].part_of_speech[0] != '\0');
            CHECK(r->meanings[0].definition_count >= 1);
            CHECK(r->meanings[0].definitions[0].text[0] != '\0');
        }
        mos_dictionary_result_free(r);
    }

    /* Normalization variants land on the same seed entries. */
    struct {
        const char* query;
        const char* word;
    } norm[] = {
        {"  DOG!! ", "dog"},
        {"(person)", "person"},
        {"'zero'!", "zero"},
        {"dOg", "dog"},
        {"\tzero\r\n", "zero"},
    };
    for (size_t i = 0; i < sizeof norm / sizeof norm[0]; ++i) {
        mos_dictionary_result_t* r = NULL;
        const mos_dictionary_status_t st = mos_dictionary_lookup(norm[i].query, &r);
        CHECK(st == MOS_DICTIONARY_OK);
        CHECK(r != NULL && strcmp(r->word, norm[i].word) == 0);
        mos_dictionary_result_free(r);
    }

    /* Not found: valid seed, word absent; no seed fallback on a miss. */
    {
        mos_dictionary_result_t* r = NULL;
        const mos_dictionary_status_t st =
            mos_dictionary_lookup("zzzznotaword", &r);
        CHECK(st == MOS_DICTIONARY_NOT_FOUND);
        CHECK(r != NULL);
        if (r != NULL) {
            CHECK(r->status == MOS_DICTIONARY_NOT_FOUND);
            CHECK(r->layer == MOS_DICTIONARY_LAYER_SEED);
            CHECK(r->seed_status == MOS_DICTIONARY_NOT_FOUND);
            CHECK(r->shared_status == MOS_DICTIONARY_MISSING);
            CHECK(r->meaning_count == 0);
            CHECK(strcmp(r->word, "zzzznotaword") == 0);
        }
        mos_dictionary_result_free(r);
    }

    /* Invalid argument: no snapshot, out reset to NULL. */
    {
        mos_dictionary_result_t* r = (mos_dictionary_result_t*)(uintptr_t)1;
        CHECK(mos_dictionary_lookup(NULL, &r) == MOS_DICTIONARY_INVALID_ARGUMENT);
        CHECK(r == NULL);
        r = (mos_dictionary_result_t*)(uintptr_t)1;
        CHECK(mos_dictionary_lookup("", &r) == MOS_DICTIONARY_INVALID_ARGUMENT);
        CHECK(r == NULL);
        r = (mos_dictionary_result_t*)(uintptr_t)1;
        CHECK(mos_dictionary_lookup("   \t", &r) == MOS_DICTIONARY_INVALID_ARGUMENT);
        CHECK(r == NULL);
        r = (mos_dictionary_result_t*)(uintptr_t)1;
        CHECK(mos_dictionary_lookup("---!!!", &r) == MOS_DICTIONARY_INVALID_ARGUMENT);
        CHECK(r == NULL);
        CHECK(mos_dictionary_lookup("dog", NULL) == MOS_DICTIONARY_INVALID_ARGUMENT);

        char long_input[300];
        memset(long_input, 'a', sizeof long_input - 1u);
        long_input[sizeof long_input - 1u] = '\0';
        r = (mos_dictionary_result_t*)(uintptr_t)1;
        CHECK(mos_dictionary_lookup(long_input, &r) == MOS_DICTIONARY_INVALID_ARGUMENT);
        CHECK(r == NULL);
    }

    /* Unsupported query/interior characters are explicit and owned. */
    {
        const char* unsupported[] = {"hello_world", "caf\xC3\xA9",
                                     "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"};
        for (size_t i = 0; i < sizeof unsupported / sizeof unsupported[0]; ++i) {
            mos_dictionary_result_t* r = NULL;
            const mos_dictionary_status_t st = mos_dictionary_lookup(unsupported[i], &r);
            CHECK(st == MOS_DICTIONARY_UNSUPPORTED);
            CHECK(r != NULL);
            if (r != NULL) {
                CHECK(r->status == MOS_DICTIONARY_UNSUPPORTED);
            }
            mos_dictionary_result_free(r);
        }
    }

    /* Overlong normalized word cannot exist in v1: NOT_FOUND, bounded word. */
    {
        char word[100];
        memset(word, 'a', 80u);
        word[80] = '\0';
        mos_dictionary_result_t* r = NULL;
        const mos_dictionary_status_t st = mos_dictionary_lookup(word, &r);
        CHECK(st == MOS_DICTIONARY_NOT_FOUND);
        CHECK(r != NULL);
        if (r != NULL) {
            CHECK(strlen(r->word) == MOS_DICTIONARY_MAX_WORD_BYTES);
        }
        mos_dictionary_result_free(r);
    }

    /* Repeated queries and copy lifetime: snapshot owns its inline strings. */
    {
        mos_dictionary_result_t* dog = NULL;
        mos_dictionary_result_t* person = NULL;
        CHECK(mos_dictionary_lookup("dog", &dog) == MOS_DICTIONARY_OK);
        CHECK(mos_dictionary_lookup("person", &person) == MOS_DICTIONARY_OK);
        CHECK(dog != NULL && person != NULL);
        if (dog != NULL) {
            char saved_def[MOS_DICTIONARY_MAX_DEFINITION_BYTES + 1];
            snprintf(saved_def, sizeof saved_def, "%s", find_def_text(dog));
            mos_dictionary_result_t copied = *dog;
            mos_dictionary_result_free(dog);
            CHECK(strcmp(copied.word, "dog") == 0);
            CHECK(strcmp(find_def_text(&copied), saved_def) == 0);
            CHECK(saved_def[0] != '\0');
        }
        mos_dictionary_result_free(person);
        for (int i = 0; i < 200; ++i) {
            const char* q = (i % 3 == 0) ? "dog" : ((i % 3 == 1) ? "person" : "zero");
            mos_dictionary_result_t* r = NULL;
            const mos_dictionary_status_t st = mos_dictionary_lookup(q, &r);
            CHECK(st == MOS_DICTIONARY_OK);
            CHECK(r != NULL && strcmp(r->word, q) == 0);
            mos_dictionary_result_free(r);
        }
        mos_dictionary_result_free(NULL);
    }
}

/* ------------------------------------------- shared preference/fallback ---- */

static void test_shared_preference_and_fallback(const char* seed_path, const char* work) {
    char good_root[900];
    char good_path[1000];
    char bad_root[900];
    char bad_path[1000];
    char missing_seed[1000];
    snprintf(good_root, sizeof good_root, "%s/sd", work);
    snprintf(bad_root, sizeof bad_root, "%s/badsd", work);
    snprintf(missing_seed, sizeof missing_seed, "%s/no-such-seed.mosdict", work);
    CHECK(mkdir_p(good_root));
    CHECK(mkdir_p(bad_root));
    CHECK(make_shared_path(good_root, good_path, sizeof good_path));
    CHECK(make_shared_path(bad_root, bad_path, sizeof bad_path));
    CHECK(ensure_parent_dir(good_path));
    CHECK(ensure_parent_dir(bad_path));

    /* Mini shared dictionary with 3 blocks (stride 2). */
    test_entry_t entries[5];
    memset(entries, 0, sizeof entries);
    entries[0] = build_simple_entry("alpha", "noun", "first shared definition", "", true);
    entries[1] = build_simple_entry("beta", "noun", "second shared definition", "", true);
    entries[2] = build_simple_entry("dog", "noun", "shared dog definition", "shared example", true);
    entries[3] = build_simple_entry("share", "verb", "share a thing", "", true);
    entries[4] = build_simple_entry("sharedonly", "noun", "only in shared", "", true);
    bool entries_ok = true;
    for (size_t i = 0; i < 5; ++i) {
        entries_ok = entries_ok && entries[i].record != NULL;
    }
    CHECK(entries_ok);
    if (!entries_ok) {
        free_entries(entries, 5);
        return;
    }
    size_t mini_size = 0;
    uint8_t* mini = build_file_from_entries(entries, 5, 2, &mini_size);
    free_entries(entries, 5);
    CHECK(mini != NULL && mini_size > TEST_HEADER_SIZE);
    if (mini == NULL) {
        return;
    }
    CHECK(write_file(good_path, mini, mini_size));

    CHECK(mos_dictionary_set_paths(good_root, seed_path) == 0);

    /* Valid shared file wins over seed. */
    {
        mos_dictionary_result_t* r = NULL;
        CHECK(mos_dictionary_lookup("dog", &r) == MOS_DICTIONARY_OK);
        CHECK(r != NULL);
        if (r != NULL) {
            CHECK(r->status == MOS_DICTIONARY_OK);
            CHECK(r->layer == MOS_DICTIONARY_LAYER_SHARED);
            CHECK(!r->fell_back);
            CHECK(r->shared_status == MOS_DICTIONARY_OK);
            CHECK(r->seed_status == MOS_DICTIONARY_UNUSED);
            CHECK(r->source == 1);
            CHECK(strcmp(find_def_text(r), "shared dog definition") == 0);
            CHECK(r->meaning_count >= 1);
            if (r->meaning_count >= 1 && r->meanings[0].definition_count >= 1) {
                CHECK(strcmp(r->meanings[0].definitions[0].example, "shared example") == 0);
            }
        }
        mos_dictionary_result_free(r);
    }
    {
        mos_dictionary_result_t* r = NULL;
        CHECK(mos_dictionary_lookup("  Dog! ", &r) == MOS_DICTIONARY_OK);
        CHECK(r != NULL && r->layer == MOS_DICTIONARY_LAYER_SHARED &&
              strcmp(r->word, "dog") == 0);
        mos_dictionary_result_free(r);
    }
    {
        /* A base-form hit names the base form. */
        mos_dictionary_result_t* r = NULL;
        CHECK(mos_dictionary_lookup("Dogs,", &r) == MOS_DICTIONARY_OK);
        CHECK(r != NULL && r->layer == MOS_DICTIONARY_LAYER_SHARED && strcmp(r->word, "dog") == 0);
        mos_dictionary_result_free(r);
    }
    /* Multi-block lookups and misses. */
    struct {
        const char* query;
        mos_dictionary_status_t expected;
        const char* def;
    } probes[] = {
        {"alpha", MOS_DICTIONARY_OK, "first shared definition"},
        {"beta", MOS_DICTIONARY_OK, "second shared definition"},
        {"share", MOS_DICTIONARY_OK, "share a thing"},
        {"sharedonly", MOS_DICTIONARY_OK, "only in shared"},
        {"shared", MOS_DICTIONARY_OK, "share a thing"}, /* base form of "shared" */
        {"shares", MOS_DICTIONARY_OK, "share a thing"},
        {"sharing", MOS_DICTIONARY_OK, "share a thing"},
        {"betas", MOS_DICTIONARY_OK, "second shared definition"},
        {"sharedly", MOS_DICTIONARY_NOT_FOUND, ""},
        {"zebra", MOS_DICTIONARY_NOT_FOUND, ""},
        {"aaa", MOS_DICTIONARY_NOT_FOUND, ""},
        {"person", MOS_DICTIONARY_NOT_FOUND, ""}, /* seed has it; shared miss stays shared */
    };
    for (size_t i = 0; i < sizeof probes / sizeof probes[0]; ++i) {
        mos_dictionary_result_t* r = NULL;
        const mos_dictionary_status_t st = mos_dictionary_lookup(probes[i].query, &r);
        CHECK(st == probes[i].expected);
        CHECK(r != NULL);
        if (r != NULL) {
            CHECK(r->status == probes[i].expected);
            CHECK(r->layer == MOS_DICTIONARY_LAYER_SHARED);
            CHECK(!r->fell_back);
            if (st == MOS_DICTIONARY_OK) {
                CHECK(strcmp(find_def_text(r), probes[i].def) == 0);
            } else {
                CHECK(r->shared_status == MOS_DICTIONARY_NOT_FOUND);
                CHECK(r->seed_status == MOS_DICTIONARY_UNUSED);
                CHECK(r->meaning_count == 0);
            }
        }
        mos_dictionary_result_free(r);
    }

    /* Card loss / removed shared file between calls: no cached fd/index. */
    CHECK(remove(good_path) == 0);
    {
        mos_dictionary_result_t* r = NULL;
        CHECK(mos_dictionary_lookup("dog", &r) == MOS_DICTIONARY_OK);
        CHECK(r != NULL);
        if (r != NULL) {
            CHECK(r->layer == MOS_DICTIONARY_LAYER_SEED);
            CHECK(r->fell_back);
            CHECK(r->shared_status == MOS_DICTIONARY_MISSING);
            CHECK(r->seed_status == MOS_DICTIONARY_OK);
            CHECK(strcmp(find_def_text(r), "shared dog definition") != 0);
            CHECK(find_def_text(r)[0] != '\0');
        }
        mos_dictionary_result_free(r);
    }

    /* Corrupt shared header falls back to seed safely. */
    {
        uint8_t garbage[80];
        memset(garbage, 0xA5, sizeof garbage);
        memcpy(garbage, "NOTMOSD", 7);
        CHECK(write_file(good_path, garbage, sizeof garbage));
        mos_dictionary_result_t* r = NULL;
        CHECK(mos_dictionary_lookup("person", &r) == MOS_DICTIONARY_OK);
        CHECK(r != NULL);
        if (r != NULL) {
            CHECK(r->layer == MOS_DICTIONARY_LAYER_SEED);
            CHECK(r->fell_back);
            CHECK(r->shared_status == MOS_DICTIONARY_UNSUPPORTED);
            CHECK(r->seed_status == MOS_DICTIONARY_OK);
        }
        mos_dictionary_result_free(r);
    }

    /* Truncated shared file falls back to seed. */
    CHECK(write_file(good_path, mini, 17u));
    {
        mos_dictionary_result_t* r = NULL;
        CHECK(mos_dictionary_lookup("zero", &r) == MOS_DICTIONARY_OK);
        CHECK(r != NULL && r->layer == MOS_DICTIONARY_LAYER_SEED && r->fell_back);
        if (r != NULL) {
            CHECK(r->shared_status == MOS_DICTIONARY_CORRUPT);
            CHECK(r->seed_status == MOS_DICTIONARY_OK);
        }
        mos_dictionary_result_free(r);
    }

    /* Valid shared again works; directory at the path is unusable and falls back. */
    CHECK(write_file(good_path, mini, mini_size));
    CHECK(remove(good_path) == 0);
    CHECK(mkdir(good_path, 0700) == 0);
    {
        mos_dictionary_result_t* r = NULL;
        CHECK(mos_dictionary_lookup("dog", &r) == MOS_DICTIONARY_OK);
        CHECK(r != NULL);
        if (r != NULL) {
            CHECK(r->layer == MOS_DICTIONARY_LAYER_SEED);
            CHECK(r->fell_back);
            CHECK(r->shared_status != MOS_DICTIONARY_OK);
            CHECK(r->shared_status != MOS_DICTIONARY_UNUSED);
            CHECK(r->seed_status == MOS_DICTIONARY_OK);
        }
        mos_dictionary_result_free(r);
    }
    CHECK(rmdir(good_path) == 0);

    /* Unreadable shared file (when not root) falls back to seed. */
    CHECK(write_file(good_path, mini, mini_size));
    CHECK(chmod(good_path, 0000) == 0);
    {
        mos_dictionary_result_t* r = NULL;
        const mos_dictionary_status_t st = mos_dictionary_lookup("dog", &r);
        CHECK(st == MOS_DICTIONARY_OK);
        CHECK(r != NULL);
        if (r != NULL) {
            if (geteuid() != 0) {
                CHECK(r->layer == MOS_DICTIONARY_LAYER_SEED);
                CHECK(r->fell_back);
                CHECK(r->shared_status == MOS_DICTIONARY_ERROR);
                CHECK(r->seed_status == MOS_DICTIONARY_OK);
            } else {
                CHECK(r->layer == MOS_DICTIONARY_LAYER_SHARED ||
                      r->layer == MOS_DICTIONARY_LAYER_SEED);
            }
        }
        mos_dictionary_result_free(r);
    }
    CHECK(chmod(good_path, 0600) == 0);
    CHECK(remove(good_path) == 0);

    /* Same 4-byte prefix across blocks (duplicate block keys) resolves by full
     * first headword, not only by the 4-byte block table key. */
    {
        test_entry_t same[3];
        memset(same, 0, sizeof same);
        same[0] = build_simple_entry("dogs", "noun", "plural canines", "", true);
        same[1] = build_simple_entry("dogsx", "noun", "dogs x", "", true);
        same[2] = build_simple_entry("dogt", "noun", "dogs t", "", true);
        CHECK(same[0].record != NULL && same[1].record != NULL && same[2].record != NULL);
        if (same[0].record != NULL && same[1].record != NULL && same[2].record != NULL) {
            size_t same_size = 0;
            uint8_t* same_file = build_file_from_entries(same, 3, 1, &same_size);
            CHECK(same_file != NULL);
            if (same_file != NULL) {
                CHECK(write_file(good_path, same_file, same_size));
                CHECK(mos_dictionary_set_paths(good_root, seed_path) == 0);
                const char* words[] = {"dogs", "dogsx", "dogt"};
                for (size_t i = 0; i < 3; ++i) {
                    mos_dictionary_result_t* r = NULL;
                    CHECK(mos_dictionary_lookup(words[i], &r) == MOS_DICTIONARY_OK);
                    CHECK(r != NULL && r->layer == MOS_DICTIONARY_LAYER_SHARED &&
                          strcmp(r->word, words[i]) == 0);
                    mos_dictionary_result_free(r);
                }
                mos_dictionary_result_t* r = NULL;
                CHECK(mos_dictionary_lookup("dog", &r) == MOS_DICTIONARY_NOT_FOUND);
                CHECK(r != NULL && r->layer == MOS_DICTIONARY_LAYER_SHARED);
                mos_dictionary_result_free(r);
                CHECK(remove(good_path) == 0);
            }
            free(same_file);
        }
        free_entries(same, 3);
    }

    /* Reset clears overrides and workspace; with no seed configured both fail. */
    mos_dictionary_reset();
    {
        mos_dictionary_result_t* r = NULL;
        const mos_dictionary_status_t st = mos_dictionary_lookup("dog", &r);
        CHECK(st == MOS_DICTIONARY_MISSING);
        CHECK(r != NULL);
        if (r != NULL) {
            CHECK(r->status == MOS_DICTIONARY_MISSING);
            CHECK(r->layer == MOS_DICTIONARY_LAYER_NONE);
            CHECK(!r->fell_back);
            CHECK(r->shared_status == MOS_DICTIONARY_MISSING);
            CHECK(r->seed_status == MOS_DICTIONARY_MISSING);
        }
        mos_dictionary_result_free(r);
    }

    /* Both sources corrupt/missing: explicit final status priority. */
    {
        uint8_t bad[80];
        memset(bad, 0, sizeof bad);
        memcpy(bad, "NOTMOSDICT", 10);
        CHECK(write_file(bad_path, bad, sizeof bad));
        CHECK(mos_dictionary_set_paths(bad_root, missing_seed) == 0);
        mos_dictionary_result_t* r = NULL;
        const mos_dictionary_status_t st = mos_dictionary_lookup("dog", &r);
        CHECK(st == MOS_DICTIONARY_UNSUPPORTED);
        CHECK(r != NULL);
        if (r != NULL) {
            CHECK(r->shared_status == MOS_DICTIONARY_UNSUPPORTED);
            CHECK(r->seed_status == MOS_DICTIONARY_MISSING);
            CHECK(r->layer == MOS_DICTIONARY_LAYER_NONE);
        }
        mos_dictionary_result_free(r);
        CHECK(remove(bad_path) == 0);

        /* Shared missing + seed corrupt -> CORRUPT (seed is the last source). */
        uint8_t bad_seed[80];
        memset(bad_seed, 0, sizeof bad_seed);
        memcpy(bad_seed, "NOPE", 4);
        char corrupt_seed[1000];
        snprintf(corrupt_seed, sizeof corrupt_seed, "%s/corrupt-seed.mosdict", work);
        CHECK(write_file(corrupt_seed, bad_seed, sizeof bad_seed));
        CHECK(mos_dictionary_set_paths(good_root, corrupt_seed) == 0);
        r = NULL;
        CHECK(mos_dictionary_lookup("dog", &r) == MOS_DICTIONARY_UNSUPPORTED);
        CHECK(r != NULL && r->shared_status == MOS_DICTIONARY_MISSING &&
              r->seed_status == MOS_DICTIONARY_UNSUPPORTED);
        mos_dictionary_result_free(r);
        CHECK(remove(corrupt_seed) == 0);
    }

    free(mini);
}

/* ------------------------------------------------ corrupt/format vectors --- */

static void expect_failure_with_missing_seed(const char* path, const uint8_t* data,
                                             size_t len, const char* query,
                                             mos_dictionary_status_t expected) {
    CHECK(write_file(path, data, len));
    mos_dictionary_result_t* r = NULL;
    const mos_dictionary_status_t st = mos_dictionary_lookup(query, &r);
    CHECK(st == expected);
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK(r->status == expected);
        CHECK(r->shared_status == expected);
        CHECK(r->seed_status == MOS_DICTIONARY_MISSING);
        CHECK(r->layer == MOS_DICTIONARY_LAYER_NONE);
        CHECK(!r->fell_back);
        CHECK(r->meaning_count == 0);
    }
    mos_dictionary_result_free(r);
}

static void expect_shared_ok(const char* path, const uint8_t* data, size_t len,
                             const char* query, const char* expected_def) {
    CHECK(write_file(path, data, len));
    mos_dictionary_result_t* r = NULL;
    const mos_dictionary_status_t st = mos_dictionary_lookup(query, &r);
    CHECK(st == MOS_DICTIONARY_OK);
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK(r->layer == MOS_DICTIONARY_LAYER_SHARED);
        CHECK(r->status == MOS_DICTIONARY_OK);
        CHECK(r->shared_status == MOS_DICTIONARY_OK);
        CHECK(r->seed_status == MOS_DICTIONARY_UNUSED);
        if (expected_def != NULL) {
            CHECK(strcmp(find_def_text(r), expected_def) == 0);
        }
    }
    mos_dictionary_result_free(r);
}

static void test_corrupt_and_limits(const char* work) {
    char bad_root[900];
    char bad_path[1000];
    char missing_seed[1000];
    snprintf(bad_root, sizeof bad_root, "%s/badsd", work);
    snprintf(missing_seed, sizeof missing_seed, "%s/no-such-seed.mosdict", work);
    CHECK(make_shared_path(bad_root, bad_path, sizeof bad_path));
    CHECK(ensure_parent_dir(bad_path));
    CHECK(mos_dictionary_set_paths(bad_root, missing_seed) == 0);

    size_t base_size = 0;
    uint8_t* base = build_single_file_simple("dog", "noun", "a domestic canine",
                                             "the dog barked", false, &base_size);
    CHECK(base != NULL && base_size > TEST_HEADER_SIZE + 32u);
    if (base == NULL) {
        return;
    }
    const uint32_t data_offset = rd32le(base + 32);

    expect_shared_ok(bad_path, base, base_size, "dog", "a domestic canine");
    {
        mos_dictionary_result_t* r = NULL;
        CHECK(mos_dictionary_lookup("cat", &r) == MOS_DICTIONARY_NOT_FOUND);
        CHECK(r != NULL && r->layer == MOS_DICTIONARY_LAYER_SHARED);
        mos_dictionary_result_free(r);
    }

    /* Truncated header/file. */
    expect_failure_with_missing_seed(bad_path, base, 10u, "dog", MOS_DICTIONARY_CORRUPT);
    expect_failure_with_missing_seed(bad_path, base, base_size - 5u, "dog",
                                     MOS_DICTIONARY_CORRUPT);

    uint8_t* buf = (uint8_t*)malloc(base_size);
    CHECK(buf != NULL);
    if (buf != NULL) {
        /* Magic/version/source/header fields. */
        memcpy(buf, base, base_size);
        buf[0] = 'X';
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_UNSUPPORTED);
        memcpy(buf, base, base_size);
        wr16le(buf + 8, 2u);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_UNSUPPORTED);
        memcpy(buf, base, base_size);
        buf[10] = 3u;
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_UNSUPPORTED);
        memcpy(buf, base, base_size);
        buf[11] = 1u;
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        buf[42] = 1u;
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr16le(buf + 40, 0u);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr16le(buf + 40, 1025u);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_UNSUPPORTED);
        memcpy(buf, base, base_size);
        wr32le(buf + 12, 0u);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + 12, 0xFFFFFFFFu);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_UNSUPPORTED);
        memcpy(buf, base, base_size);
        wr32le(buf + 36, 0xFFFFFFFFu);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_UNSUPPORTED);
        memcpy(buf, base, base_size);
        wr32le(buf + 36, (uint32_t)base_size - 1u);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + 20, 45u);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + 16, 2u);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + 24, 0xFFFFFFF0u);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + 28, 0xFFFFFFFFu);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + 32, (uint32_t)base_size);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);

        /* Block table corruption: key mismatch and bad index offset. */
        memcpy(buf, base, base_size);
        buf[44] ^= 0xFFu;
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + 48, data_offset);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + 48, 0xFFFFFFFFu);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);

        /* Index record corruption (single block starts at 52). */
        memcpy(buf, base, base_size);
        buf[52] = 1u; /* first record shared must be 0 */
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        buf[53] = 0u; /* suffix_len 0 */
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        buf[53] = 255u; /* suffix_len beyond word limit */
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        {
            /* Record offset in index points before data_offset. */
            const uint32_t index_at = TEST_HEADER_SIZE + TEST_BLOCK_RECORD_SIZE;
            wr32le(buf + index_at + 2u, 0u);
        }
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);

        /* Entry header corruption. */
        const uint32_t ro = data_offset;
        memcpy(buf, base, base_size);
        buf[ro + 2u] = 1u; /* reserved */
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr16le(buf + ro, 2u); /* unsupported codec */
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_UNSUPPORTED);
        memcpy(buf, base, base_size);
        wr32le(buf + ro + 4u, 0xFFFFFFFFu); /* raw_len huge */
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + ro + 4u, 1u); /* raw_len < 2 */
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + ro + 8u, 0u); /* data_len 0 */
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        wr32le(buf + ro + 8u, 0xFFFFFFFFu);
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);
        memcpy(buf, base, base_size);
        {
            const uint32_t rl = rd32le(base + ro + 4u);
            wr32le(buf + ro, 0u); /* force codec 0 with mismatched data_len */
            wr32le(buf + ro + 8u, rl - 1u);
        }
        expect_failure_with_missing_seed(bad_path, buf, base_size, "dog",
                                         MOS_DICTIONARY_CORRUPT);

        /* Header-consistent truncated entry data: adjust file_size and file len
         * so parse reaches lookup_entry and bounds-check data_len. */
        {
            uint8_t* cut = (uint8_t*)malloc(base_size - 1u);
            CHECK(cut != NULL);
            if (cut != NULL) {
                memcpy(cut, base, base_size - 1u);
                wr32le(cut + 36, (uint32_t)(base_size - 1u));
                expect_failure_with_missing_seed(bad_path, cut, base_size - 1u, "dog",
                                                 MOS_DICTIONARY_CORRUPT);
                free(cut);
            }
        }
        free(buf);
    }

    /* Compressed (raw DEFLATE) entry: corrupt stream and wrong raw_len. */
    {
        char long_def[900];
        memset(long_def, 'r', sizeof long_def - 1u);
        long_def[sizeof long_def - 1u] = '\0';
        size_t comp_size = 0;
        uint8_t* comp_file =
            build_single_file_simple("dog", "noun", long_def, "", true, &comp_size);
        CHECK(comp_file != NULL && comp_size > data_offset + TEST_ENTRY_HEADER_SIZE + 10u);
        if (comp_file != NULL) {
            expect_shared_ok(bad_path, comp_file, comp_size, "dog", NULL);
            {
                mos_dictionary_result_t* r = NULL;
                CHECK(mos_dictionary_lookup("dog", &r) == MOS_DICTIONARY_OK);
                CHECK(r != NULL);
                if (r != NULL) {
                    CHECK(r->truncated);
                    CHECK(r->meanings[0].definitions[0].text_truncated);
                    CHECK(strlen(r->meanings[0].definitions[0].text) ==
                          MOS_DICTIONARY_MAX_DEFINITION_BYTES);
                }
                mos_dictionary_result_free(r);
            }
            const uint32_t ro2 = rd32le(comp_file + 32);
            CHECK(rd16le(comp_file + ro2) == 1);
            uint8_t* corrupt = (uint8_t*)malloc(comp_size);
            CHECK(corrupt != NULL);
            if (corrupt != NULL) {
                memcpy(corrupt, comp_file, comp_size);
                corrupt[ro2 + TEST_ENTRY_HEADER_SIZE] ^= 0xFFu;
                expect_failure_with_missing_seed(bad_path, corrupt, comp_size, "dog",
                                                 MOS_DICTIONARY_CORRUPT);
                memcpy(corrupt, comp_file, comp_size);
                wr32le(corrupt + ro2 + 4u, rd32le(comp_file + ro2 + 4u) + 1u);
                expect_failure_with_missing_seed(bad_path, corrupt, comp_size, "dog",
                                                 MOS_DICTIONARY_CORRUPT);
                free(corrupt);
            }
            free(comp_file);
        }
    }

    /* Malformed payload vectors (structurally valid record envelope). */
    {
        uint8_t payload[256];
        size_t at = 0;
        uint8_t* file = NULL;
        size_t fsize = 0;

        /* Payload version != 1 -> UNSUPPORTED. */
        payload[0] = 2u;
        payload[1] = 1u;
        file = build_single_file_payload("dog", payload, 2u, false, &fsize);
        if (file != NULL) {
            expect_failure_with_missing_seed(bad_path, file, fsize, "dog",
                                             MOS_DICTIONARY_UNSUPPORTED);
            free(file);
        }

        /* meaning_count == 0. */
        payload[0] = 1u;
        payload[1] = 0u;
        file = build_single_file_payload("dog", payload, 2u, false, &fsize);
        if (file != NULL) {
            expect_failure_with_missing_seed(bad_path, file, fsize, "dog",
                                             MOS_DICTIONARY_CORRUPT);
            free(file);
        }

        /* pos_len truncated / zero / over format max. */
        at = 0;
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 5u);
        put_u8(payload, sizeof payload, &at, 'n');
        file = build_single_file_payload("dog", payload, at, false, &fsize);
        if (file != NULL) {
            expect_failure_with_missing_seed(bad_path, file, fsize, "dog",
                                             MOS_DICTIONARY_CORRUPT);
            free(file);
        }
        at = 0;
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 0u);
        file = build_single_file_payload("dog", payload, at, false, &fsize);
        if (file != NULL) {
            expect_failure_with_missing_seed(bad_path, file, fsize, "dog",
                                             MOS_DICTIONARY_CORRUPT);
            free(file);
        }
        at = 0;
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 30u);
        for (int i = 0; i < 30; ++i) {
            put_u8(payload, sizeof payload, &at, (uint8_t)'n');
        }
        put_u8(payload, sizeof payload, &at, 1u);
        put_u16(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, (uint8_t)'d');
        put_u16(payload, sizeof payload, &at, 0u);
        file = build_single_file_payload("dog", payload, at, false, &fsize);
        if (file != NULL) {
            expect_failure_with_missing_seed(bad_path, file, fsize, "dog",
                                             MOS_DICTIONARY_CORRUPT);
            free(file);
        }

        /* def_count 0. */
        at = 0;
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 4u);
        put_bytes(payload, sizeof payload, &at, "noun", 4u);
        put_u8(payload, sizeof payload, &at, 0u);
        file = build_single_file_payload("dog", payload, at, false, &fsize);
        if (file != NULL) {
            expect_failure_with_missing_seed(bad_path, file, fsize, "dog",
                                             MOS_DICTIONARY_CORRUPT);
            free(file);
        }

        /* def_len overrun. */
        at = 0;
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 4u);
        put_bytes(payload, sizeof payload, &at, "noun", 4u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u16(payload, sizeof payload, &at, 0xFFFFu);
        put_u8(payload, sizeof payload, &at, 'x');
        file = build_single_file_payload("dog", payload, at, false, &fsize);
        if (file != NULL) {
            expect_failure_with_missing_seed(bad_path, file, fsize, "dog",
                                             MOS_DICTIONARY_CORRUPT);
            free(file);
        }

        /* ex_len overrun. */
        at = 0;
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 4u);
        put_bytes(payload, sizeof payload, &at, "noun", 4u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u16(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 'd');
        put_u16(payload, sizeof payload, &at, 0xFFFFu);
        put_u8(payload, sizeof payload, &at, 'e');
        file = build_single_file_payload("dog", payload, at, false, &fsize);
        if (file != NULL) {
            expect_failure_with_missing_seed(bad_path, file, fsize, "dog",
                                             MOS_DICTIONARY_CORRUPT);
            free(file);
        }

        /* Trailing payload byte. */
        at = 0;
        CHECK(encode_payload_one("noun", "d", "e", payload, sizeof payload, &at));
        put_u8(payload, sizeof payload, &at, 0u);
        file = build_single_file_payload("dog", payload, at, false, &fsize);
        if (file != NULL) {
            expect_failure_with_missing_seed(bad_path, file, fsize, "dog",
                                             MOS_DICTIONARY_CORRUPT);
            free(file);
        }

        /* Embedded NUL in definition text. */
        at = 0;
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 4u);
        put_bytes(payload, sizeof payload, &at, "noun", 4u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u16(payload, sizeof payload, &at, 3u);
        put_u8(payload, sizeof payload, &at, 'a');
        put_u8(payload, sizeof payload, &at, 0u);
        put_u8(payload, sizeof payload, &at, 'b');
        put_u16(payload, sizeof payload, &at, 0u);
        file = build_single_file_payload("dog", payload, at, false, &fsize);
        if (file != NULL) {
            expect_failure_with_missing_seed(bad_path, file, fsize, "dog",
                                             MOS_DICTIONARY_CORRUPT);
            free(file);
        }
    }

    /* Output caps and truncation flags for large text/counts. */
    {
        uint8_t payload[TEST_MAX_RAW + 1];
        uint8_t def[420];
        uint8_t ex[260];
        memset(def, 'a', sizeof def);
        memset(ex, 'b', sizeof ex);
        size_t at = 0;
        bool ok = put_u8(payload, sizeof payload, &at, 1u) &&
                  put_u8(payload, sizeof payload, &at, 1u) &&
                  put_u8(payload, sizeof payload, &at, 4u) &&
                  put_bytes(payload, sizeof payload, &at, "noun", 4u) &&
                  put_u8(payload, sizeof payload, &at, 1u) &&
                  put_u16(payload, sizeof payload, &at, (uint16_t)sizeof def) &&
                  put_bytes(payload, sizeof payload, &at, def, sizeof def) &&
                  put_u16(payload, sizeof payload, &at, (uint16_t)sizeof ex) &&
                  put_bytes(payload, sizeof payload, &at, ex, sizeof ex);
        CHECK(ok);
        if (ok) {
            size_t fsize = 0;
            uint8_t* file = build_single_file_payload("dog", payload, at, false, &fsize);
            CHECK(file != NULL);
            if (file != NULL) {
                CHECK(write_file(bad_path, file, fsize));
                mos_dictionary_result_t* r = NULL;
                CHECK(mos_dictionary_lookup("dog", &r) == MOS_DICTIONARY_OK);
                CHECK(r != NULL);
                if (r != NULL) {
                    CHECK(r->truncated);
                    CHECK(r->meaning_count == 1);
                    CHECK(r->meanings[0].definition_count == 1);
                    CHECK(strlen(r->meanings[0].definitions[0].text) ==
                          MOS_DICTIONARY_MAX_DEFINITION_BYTES);
                    CHECK(strlen(r->meanings[0].definitions[0].example) ==
                          MOS_DICTIONARY_MAX_EXAMPLE_BYTES);
                    CHECK(r->meanings[0].definitions[0].text_truncated);
                    CHECK(r->meanings[0].definitions[0].example_truncated);
                }
                mos_dictionary_result_free(r);
                free(file);
            }
        }

        /* Truncate UTF-8 on a codepoint boundary: 319 'a' + C3 A9. */
        at = 0;
        uint8_t utf_def[321];
        memset(utf_def, 'a', 319u);
        utf_def[319] = 0xC3u;
        utf_def[320] = 0xA9u;
        ok = put_u8(payload, sizeof payload, &at, 1u) &&
             put_u8(payload, sizeof payload, &at, 1u) &&
             put_u8(payload, sizeof payload, &at, 4u) &&
             put_bytes(payload, sizeof payload, &at, "noun", 4u) &&
             put_u8(payload, sizeof payload, &at, 1u) &&
             put_u16(payload, sizeof payload, &at, (uint16_t)sizeof utf_def) &&
             put_bytes(payload, sizeof payload, &at, utf_def, sizeof utf_def) &&
             put_u16(payload, sizeof payload, &at, 0u);
        CHECK(ok);
        if (ok) {
            size_t fsize = 0;
            uint8_t* file = build_single_file_payload("dog", payload, at, false, &fsize);
            CHECK(file != NULL);
            if (file != NULL) {
                expect_shared_ok(bad_path, file, fsize, "dog", NULL);
                /* Re-open result to inspect truncation details. */
                mos_dictionary_result_t* r = NULL;
                CHECK(mos_dictionary_lookup("dog", &r) == MOS_DICTIONARY_OK);
                CHECK(r != NULL);
                if (r != NULL) {
                    CHECK(r->meanings[0].definitions[0].text_truncated);
                    CHECK(strlen(r->meanings[0].definitions[0].text) == 319u);
                }
                mos_dictionary_result_free(r);
                free(file);
            }
        }

        /* 5 meanings (stored count capped at 4, flagged). */
        at = 0;
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 5u);
        for (int m = 0; m < 5; ++m) {
            put_u8(payload, sizeof payload, &at, 4u);
            put_bytes(payload, sizeof payload, &at, "noun", 4u);
            put_u8(payload, sizeof payload, &at, 1u);
            put_u16(payload, sizeof payload, &at, 1u);
            put_u8(payload, sizeof payload, &at, (uint8_t)('a' + m));
            put_u16(payload, sizeof payload, &at, 0u);
        }
        {
            size_t fsize = 0;
            uint8_t* file = build_single_file_payload("dog", payload, at, false, &fsize);
            CHECK(file != NULL);
            if (file != NULL) {
                CHECK(write_file(bad_path, file, fsize));
                mos_dictionary_result_t* r = NULL;
                CHECK(mos_dictionary_lookup("dog", &r) == MOS_DICTIONARY_OK);
                CHECK(r != NULL);
                if (r != NULL) {
                    CHECK(r->truncated);
                    CHECK(r->meaning_count == MOS_DICTIONARY_MAX_MEANINGS);
                }
                mos_dictionary_result_free(r);
                free(file);
            }
        }

        /* 5 definitions in one meaning (stored count capped at 4, flagged). */
        at = 0;
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 1u);
        put_u8(payload, sizeof payload, &at, 4u);
        put_bytes(payload, sizeof payload, &at, "noun", 4u);
        put_u8(payload, sizeof payload, &at, 5u);
        for (int d = 0; d < 5; ++d) {
            put_u16(payload, sizeof payload, &at, 1u);
            put_u8(payload, sizeof payload, &at, (uint8_t)('a' + d));
            put_u16(payload, sizeof payload, &at, 0u);
        }
        {
            size_t fsize = 0;
            uint8_t* file = build_single_file_payload("dog", payload, at, false, &fsize);
            CHECK(file != NULL);
            if (file != NULL) {
                CHECK(write_file(bad_path, file, fsize));
                mos_dictionary_result_t* r = NULL;
                CHECK(mos_dictionary_lookup("dog", &r) == MOS_DICTIONARY_OK);
                CHECK(r != NULL);
                if (r != NULL) {
                    CHECK(r->truncated);
                    CHECK(r->meaning_count == 1);
                    CHECK(r->meanings[0].definition_count ==
                          MOS_DICTIONARY_MAX_DEFINITIONS_PER_MEANING);
                }
                mos_dictionary_result_free(r);
                free(file);
            }
        }
    }

    /* After error cleanup a valid file works again and the workspace is clean. */
    expect_shared_ok(bad_path, base, base_size, "dog", "a domestic canine");
    CHECK(remove(bad_path) == 0);
    free(base);
}

/* ------------------------------------------------------------ concurrency -- */

typedef struct {
    const char* query;
    int expect_status;
    int iterations;
    int errors;
} worker_arg_t;

static void* lookup_worker(void* arg) {
    worker_arg_t* a = (worker_arg_t*)arg;
    int errors = 0;
    for (int i = 0; i < a->iterations; ++i) {
        mos_dictionary_result_t* r = NULL;
        const mos_dictionary_status_t st = mos_dictionary_lookup(a->query, &r);
        if ((int)st != a->expect_status || r == NULL ||
            (int)r->status != a->expect_status) {
            ++errors;
        }
        if (r != NULL && st == MOS_DICTIONARY_OK) {
            if (strcmp(r->word, a->query) != 0 || find_def_text(r)[0] == '\0') {
                ++errors;
            }
        }
        mos_dictionary_result_free(r);
    }
    a->errors = errors;
    return NULL;
}

static void test_concurrency(const char* work) {
    char root[900];
    char path[1000];
    snprintf(root, sizeof root, "%s/sd", work);
    snprintf(path, sizeof path, "%s/metalio/e-ink/shared/dictionary/mosdict.bin", root);
    CHECK(mkdir_p(root));
    CHECK(ensure_parent_dir(path));
    test_entry_t entries[2];
    memset(entries, 0, sizeof entries);
    entries[0] = build_simple_entry("dog", "noun", "concurrent shared dog", "", true);
    entries[1] = build_simple_entry("zero", "noun", "concurrent shared zero", "", true);
    CHECK(entries[0].record != NULL && entries[1].record != NULL);
    if (entries[0].record == NULL || entries[1].record == NULL) {
        free_entries(entries, 2);
        return;
    }
    size_t len = 0;
    uint8_t* file = build_file_from_entries(entries, 2, 2, &len);
    free_entries(entries, 2);
    CHECK(file != NULL);
    if (file == NULL) {
        return;
    }
    CHECK(write_file(path, file, len));
    free(file);
    CHECK(mos_dictionary_set_paths(root, "") == 0);

    worker_arg_t args[4];
    memset(args, 0, sizeof args);
    const char* queries[4] = {"dog", "zero", "person", "dog"};
    const int statuses[4] = {MOS_DICTIONARY_OK, MOS_DICTIONARY_OK,
                             MOS_DICTIONARY_NOT_FOUND, MOS_DICTIONARY_OK};
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i) {
        args[i].query = queries[i];
        args[i].expect_status = statuses[i];
        args[i].iterations = 100;
        CHECK(pthread_create(&threads[i], NULL, lookup_worker, &args[i]) == 0);
    }
    for (int i = 0; i < 4; ++i) {
        CHECK(pthread_join(threads[i], NULL) == 0);
        CHECK(args[i].errors == 0);
    }
    CHECK(remove(path) == 0);
    mos_dictionary_reset();
}

/* ----------------------------------------------------------------- bench -- */

static int run_bench(const char* seed_path, int iterations) {
    if (mos_dictionary_set_paths("", seed_path) != 0) {
        fprintf(stderr, "bench: configure failed\n");
        return 1;
    }
    const char* words[] = {"dog", "person", "zero"};
    const int total = iterations * 3;
    int ok = 0;
    struct timespec t0;
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < iterations; ++i) {
        for (size_t w = 0; w < 3; ++w) {
            mos_dictionary_result_t* r = NULL;
            if (mos_dictionary_lookup(words[w], &r) == MOS_DICTIONARY_OK && r != NULL &&
                r->meaning_count > 0) {
                ++ok;
            }
            mos_dictionary_result_free(r);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double secs = (double)(t1.tv_sec - t0.tv_sec) +
                        (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    if (ok != total) {
        fprintf(stderr, "bench: %d/%d lookups OK\n", ok, total);
        return 1;
    }
    printf("bench: %d lookups in %.3f ms (%.2f us/lookup), seed=%s, warm host file cache\n",
           total, secs * 1e3, (secs * 1e6) / (double)total, seed_path);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 3 && strcmp(argv[1], "--bench") == 0) {
        int iterations = (argc >= 4) ? atoi(argv[3]) : 200;
        if (iterations < 1) {
            iterations = 1;
        }
        return run_bench(argv[2], iterations);
    }
    if (argc < 3) {
        fprintf(stderr, "usage: %s <seed.mosdict> <work_dir> | --bench <seed.mosdict> [iterations]\n",
                argv[0]);
        return 2;
    }
    const char* seed_path = argv[1];
    const char* work = argv[2];
    mos_dictionary_init();
    test_real_seed(seed_path);
    test_shared_preference_and_fallback(seed_path, work);
    test_corrupt_and_limits(work);
    test_concurrency(work);
    mos_dictionary_reset();
    printf("checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
