# Dictionary lookup service (P1-07)

Offline, read-only `.mosdict` v1 lookup service for the native Reader popup and
other OS consumers. Public contract: `os/interfaces/mos_dictionary.h`.
Format and validation rules: `docs/DICTIONARY-DATA-CONTRACT.md`.
Data licence: WordNet 3.1, see `data/WordNet-LICENSE.txt`.

## Behaviour

- Primary source: `<sd-root>/metalio/e-ink/shared/dictionary/mosdict.bin`
  (read from `mos_hal_sd_root()` when mounted). If that file is missing,
  unreadable, unsupported, truncated or corrupt on the lookup path, falls back
  to the compiled-in licensed seed data (`data/seed.mosdict`, embedded by
  component CMake). A valid shared file that simply lacks the word returns
  `MOS_DICTIONARY_NOT_FOUND`; there is no seed fallback on a miss.
- Indexed lookup: binary search block first headwords, bounded scan of at most
  `block_stride` (<=1024) front-coded index records in the target block, one
  entry record, bounded zlib raw DEFLATE into a 6144-byte buffer. Never scans
  the whole file or allocates proportional to untrusted header counts.
- Normalization: ASCII case-fold, trim leading/trailing ASCII whitespace and
  punctuation, keep interior `'` and `-`. Interior symbols/non-ASCII are
  `MOS_DICTIONARY_UNSUPPORTED`; empty/punctuation-only is
  `MOS_DICTIONARY_INVALID_ARGUMENT`; normalized words over 63 bytes are
  `MOS_DICTIONARY_NOT_FOUND`.
- Result: one caller-owned snapshot of fixed inline arrays (<= 16 KiB) with up
  to 4 meanings, 4 definitions per meaning, 320-byte definitions and 200-byte
  examples; truncation is flagged at field and result level. Caller must call
  `mos_dictionary_result_free(result)` (NULL safe). On
  `MOS_DICTIONARY_INVALID_ARGUMENT`, or `MOS_DICTIONARY_RESOURCE` when the
  snapshot allocation fails, `*out` is NULL; all other states return a snapshot
  whose `status` equals the return value. `shared_status`/`seed_status` report
  per-source outcomes during fallback.
- Serialization/cleanup: one static mutex (host `pthread`, device FreeRTOS
  static mutex initialized by `mos_dictionary_init()` during startup before
  Reader/consumer tasks; uninitialized firmware lookup fails safely) guards configuration and the static lookup workspace. Files
  are opened `"rb"` per call and closed on every path; zlib is ended on every
  path; no caller pointers, callbacks or open app-private handles are retained.
  `mos_dictionary_reset()` clears overrides/workspace; no files are modified.
- No writes/migration, no network fetch, no LVGL/app includes, no SDK/ABI
  changes.

## Native call example

```c
#include "mos_dictionary.h"

mos_dictionary_result_t* result = NULL;
mos_dictionary_status_t st = mos_dictionary_lookup("Dog,", &result);
if (st == MOS_DICTIONARY_OK && result != NULL && result->meaning_count > 0) {
    const mos_dictionary_meaning_t* m = &result->meanings[0];
    if (m->definition_count > 0) {
        /* m->part_of_speech, m->definitions[0].text,
         * m->definitions[0].example; result->word is "dog",
         * result->source is 1 (WordNet 3.1); result->truncated marks caps. */
    }
}
mos_dictionary_result_free(result);
```

Production calls `mos_dictionary_init()` once from `app_main` before Reader/consumer
tasks start. Lookup fails safely before initialization. Host tools/tests use
`mos_dictionary_set_paths(sd_root_or_NULL, seed_file_path_or_NULL)` to point at
a host SD root and the seed file; production uses the compiled-in seed. Host
builds define `-DMOS_DICTIONARY_HOST=1`.

## Build and host test

Component build happens through `os/CMakeLists.txt` `EXTRA_COMPONENT_DIRS`;
`idf_component.yml` uses the platform's `espressif/zlib` (same dependency as
reader; no new vendored copy/download). `data/seed.mosdict` is embedded with
`target_add_binary_data` as `_binary_seed_mosdict_start/end`.

```sh
# Host tests (compile -Wall -Wextra -Werror, ASAN/UBSAN, real seed path):
bash services/dictionary/host_test/run.sh

# Warm host timing loop (prints wall-clock us/lookup; no hardware claims):
bash services/dictionary/host_test/run.sh --bench
# Optional cold host cache attempt (needs root):
sync; echo 3 | sudo tee /proc/sys/vm/drop_caches >/dev/null && \
  bash services/dictionary/host_test/run.sh --bench
```

Device cold/warm timing after the maintainer wires main/Reader: time the first
lookup after boot/SD mount and repeated lookups around
`mos_dictionary_lookup()` in the caller (no latency numbers are claimed here).

## Limits

- Service caps: max 128 MiB file, 2,000,000 entries, stride 1024, 63-byte
  headwords, 23-byte POS, 6144-byte raw/data records, 4 stored meanings, 4
  definitions/meaning, 320-byte definition, 200-byte example, 256-byte query
  scan, 63-byte normalized word. See `docs/DICTIONARY-DATA-CONTRACT.md` for
  arithmetic/range checks and status mapping.
- Static workspace ~12 KiB (two 6144-byte buffers) plus one <=16 KiB result
  snapshot; zlib uses its standard transient inflate state/window (~tens of
  KiB) per compressed entry. No index is cached; files are reopened per lookup
  so card removal/corruption is observed safely.

## Licence

Seed data derives from WordNet 3.1, Copyright 2011 by Princeton University;
the full notice is in `data/WordNet-LICENSE.txt`. Keep that notice with copies
of the seed data/firmware per its terms. `data/seed.mosdict` and the licence
file are immutable maintainer-supplied fixtures.
