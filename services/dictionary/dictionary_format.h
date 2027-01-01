#pragma once
/* Internal `.mosdict` format/read layer for services/dictionary.
 * Public callers use os/interfaces/mos_dictionary.h only. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "mos_dictionary.h"

/* Format constants from tools/dict/build_mosdict.py; see
 * docs/DICTIONARY-DATA-CONTRACT.md. */
#define DICT_HEADER_SIZE 44u
#define DICT_BLOCK_RECORD_SIZE 8u
#define DICT_ENTRY_HEADER_SIZE 12u
#define DICT_FORMAT_VERSION 1u
#define DICT_FORMAT_MAX_WORD 63u
#define DICT_FORMAT_MAX_POS 23u
#define DICT_FORMAT_MAX_RAW 6144u
#define DICT_FORMAT_MAX_DATA 6144u

/* Service safety caps (exceeding them is UNSUPPORTED, not a crash). */
#define DICT_MAX_BLOCK_STRIDE 1024u
#define DICT_MAX_ENTRIES 2000000u
#define DICT_MAX_FILE_BYTES (128u * 1024u * 1024u)

typedef struct {
    uint16_t version;
    uint8_t source;
    uint32_t count;
    uint32_t block_count;
    uint32_t block_table_offset;
    uint32_t index_offset;
    uint32_t index_size;
    uint32_t data_offset;
    uint32_t file_size;
    uint16_t block_stride;
} dict_header_t;

typedef struct {
    bool is_memory;
    FILE* file;
    const uint8_t* memory;
    uint32_t size;
    uint32_t file_pos; /* tracked to keep sequential reads seek-free */
    dict_header_t hdr;
} dict_backend_t;

typedef struct {
    uint8_t compressed[DICT_FORMAT_MAX_DATA];
    uint8_t raw[DICT_FORMAT_MAX_RAW];
} dict_workspace_t;

mos_dictionary_status_t dict_backend_open_file(dict_backend_t* backend, const char* path);
mos_dictionary_status_t dict_backend_open_memory(dict_backend_t* backend,
                                                 const uint8_t* data, size_t len);
void dict_backend_close(dict_backend_t* backend);

/* Clear result payload fields (source/flag/counts/meanings), preserving the
 * normalized query and caller/service status fields. */
void dict_result_clear_payload(mos_dictionary_result_t* result);

/* Bounded indexed lookup against an opened/validated backend. Fills result
 * payload and source on OK/NOT_FOUND; clears payload on failure. */
mos_dictionary_status_t dict_lookup(dict_backend_t* backend, dict_workspace_t* workspace,
                                    const char* word, size_t word_len,
                                    mos_dictionary_result_t* result);
