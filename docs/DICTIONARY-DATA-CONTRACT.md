# Dictionary data contract (`.mosdict` v1)

_2026-12-16, P1-07. Exact on-disk format defined by
`tools/dict/build_mosdict.py`; this document records the format and the
read-only validation/limits implemented by `services/dictionary/`. All
integers are little-endian unless noted; text is UTF-8. Offsets are byte
offsets from file start. The service never writes or modifies files._

## 1. Header (44 bytes)

| Offset | Size | Field | Required |
|---|---|---|---|
| 0 | 8 | magic | ASCII `MOSDICT1` |
| 8 | 2 | version | `1` |
| 10 | 1 | source | `1` WordNet 3.1, `2` Wiktionary |
| 11 | 1 | reserved | `0` |
| 12 | 4 | count | headwords, `1..2,000,000` |
| 16 | 4 | block_count | `ceil(count / block_stride)` |
| 20 | 4 | block_table_offset | `44` |
| 24 | 4 | index_offset | `44 + block_count * 8` |
| 28 | 4 | index_size | front-coded index bytes, `> 0` |
| 32 | 4 | data_offset | `index_offset + index_size` |
| 36 | 4 | file_size | actual file size, `<= 128 MiB` |
| 40 | 2 | block_stride | entries/block, `1..1024` |
| 42 | 2 | reserved | `0` |

All arithmetic is widened to 64-bit before add/multiply and compared before
narrowing. Reject: short header/file, bad magic/version/source, reserved
nonzero, stride 0, count 0, any offset/table equality mismatch, actual size !=
`file_size`, or `data_offset + 12 > file_size`. Exceeding service max
(count/stride/file size) is `UNSUPPORTED`; malformed/truncated/overflowed
relations are `CORRUPT`.

## 2. Block table (`block_count * 8` bytes at offset 44)

Per block: `u32 key` (numeric value of first 4 bytes of the block's first
headword, big-endian byte order, zero-padded: `word[0]<<24 | word[1]<<16 |
word[2]<<8 | word[3]`); `u32 index_offset` (file offset of the block's first
index record, little-endian). Entry must lie inside the index region
(`index_offset <= off < data_offset`); block 0 must start at header
`index_offset`. The key must match the first decoded block headword. No block
table copy is retained.

## 3. Front-coded index (`index_size` bytes at `index_offset`)

Sorted by full headword bytes (unsigned UTF-8 bytes; generator allows lowercase
ASCII `a-z ' -`, max 63 bytes). One record per headword, `block_stride` entries
per block (last block may be shorter). Record:

- `u8 shared`: prefix length from previous headword; must be `0` for the first
  record of every block, otherwise `<= previous word length`.
- `u8 suffix_len`: `1..63`.
- `u32 record_offset`: entry record offset, little-endian.
- `u8 suffix[suffix_len]`: `shared + suffix_len <= 63`; word = previous word
  prefix + suffix, NUL-terminated in the reader's 64-byte buffer. Reconstructed
  words in a block must be strictly increasing; first block word must equal the
  block table key prefix.

Lookup searches block first words with `O(log block_count)` small probes
(block table entry + first index record), validates the selected block boundary
(first word <= query, next block first word > query when present), then scans
at most `min(block_stride, remaining count)` records in that one block (never
the whole file) until equal/greater. Each index record must stay within
`[index_offset, data_offset)` and its `record_offset` within
`[data_offset, file_size - 12]`. A target block scan that finishes without a
match must end exactly at the next block's index offset or `data_offset`.

## 4. Entry record (at `record_offset`)

| Size | Field | Rule |
|---|---|---|
| 2 | codec | `0` stored, `1` raw DEFLATE; other -> `UNSUPPORTED` |
| 2 | reserved | must be `0` |
| 4 | raw_len | inflated payload length `2..6144` |
| 4 | data_len | stored data length `1..6144`; codec 0 requires `data_len == raw_len` |
| `data_len` | data | must fit within `file_size` |

Codec 0 copies data into the raw workspace. Codec 1 inflates raw DEFLATE
(`inflateInit2(&zs, -15)`) into a 6144-byte output buffer with `avail_in =
data_len`, `avail_out = raw_len`; must return `Z_STREAM_END` with
`total_out == raw_len` and `total_in == data_len`; `inflateEnd()` runs on every
path. `Z_MEM_ERROR` -> `RESOURCE`; other deflate/stream errors -> `CORRUPT`.
`raw_len`/`data_len` over format limits or out-of-file are `CORRUPT`.

## 5. Inflated payload

- `u8 version`: must be `1` (otherwise `UNSUPPORTED`).
- `u8 meaning_count`: must be `1..255`.
- Repeated `meaning_count` times:
  - `u8 pos_len` (`1..23`), `u8 pos[pos_len]` (e.g. `noun`, `verb`,
    `adjective`, `adverb`);
  - `u8 def_count` (`1..255`);
  - repeated `def_count` times: `u16 def_len`, `u8 def[def_len]`, `u16
    example_len`, `u8 example[example_len]`.

Every length is checked against remaining payload bytes before advancing; no
NUL bytes are accepted inside pos/def/example text; final offset must equal
`raw_len` (no trailing bytes). Loops are bounded by payload length and u8
counts, never allocate per count. Service stores at most 4 meanings and 4
definitions per meaning, truncates text to 320 definition / 200 example bytes
on a UTF-8 codepoint boundary (`0xC0` continuation check), NUL-terminates, and
sets field `*_truncated` plus `result->truncated` when any meaning, definition,
or text byte is dropped. Extra valid meanings/definitions are parsed and
validated, then skipped with the truncation flag.

## 6. Service limits, states and memory

- Caps: file 128 MiB, entries 2,000,000, stride 1024, headword 63, POS 23,
  raw/data 6144, meanings 4, definitions/meaning 4, definition bytes 320,
  example bytes 200, query scan 256 bytes, normalized word 63 bytes.
- Statuses: `OK`; `NOT_FOUND` (valid source, word absent; no fallback to seed
  on a shared miss); `UNSUPPORTED` (bad magic/version/source/codec/query chars
  or header exceeding service cap); `MISSING` (no usable source/file); `CORRUPT`
  (truncation, malformed/overflow/inconsistent structure, bad deflate/payload);
  `RESOURCE` (snapshot/zlib allocation failure); `ERROR` (I/O/unreadable or
  lock unavailable); `INVALID_ARGUMENT` (NULL/empty/punctuation-only query,
  over-256-byte input, NULL out; *out NULL). `UNUSED` is diagnostic only.
- Fallback: try shared file when SD ready; on a read-path failure
  (`UNSUPPORTED`/`CORRUPT`/`MISSING`/`ERROR`/`RESOURCE`), try seed (host seed
  path or embedded read-only `services/dictionary/data/seed.mosdict`). Final
  combined failure priority: `RESOURCE > ERROR > CORRUPT > UNSUPPORTED >
  MISSING`. Snapshot fields `layer`, `fell_back`, `shared_status`, `seed_status`
  expose what happened.
- Memory: static workspace two 6144-byte buffers (`dict_workspace_t`) plus
  config strings; one caller-owned fixed snapshot (static assert <= 16384
  bytes); zlib's standard transient inflate state/window per compressed entry.
  No allocation proportional to untrusted count/length, no full index load, no
  persistent file handle. Host tests compile `-Wall -Wextra -Werror` with
  ASAN/UBSAN and real seed path; device build/emulator/device checks are owned
  by the maintainer.
- `mos_dictionary_reset()` clears overrides and workspace under lock; no file
  is opened for writing by the service. Data integrity failures never modify
  files.
