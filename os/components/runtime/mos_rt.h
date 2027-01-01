#pragma once
/* Shared internals for the Mos app runtime.
 *
 * Public contract: os/interfaces/mos_runtime.h + sdk/include/mos_api.h.
 * Nothing in this header is part of the app ABI.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mos_elf.h"
#include "mos_http.h"
#include "mos_manifest.h"
#include "mos_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MOS_RT_APPS_SUBDIR "metalio/e-ink/apps"
#define MOS_RT_CATALOG_SUBDIR "metalio/e-ink/catalog"
#define MOS_RT_SHARED_SUBDIR "metalio/e-ink/shared"
#define MOS_RT_USER_SUBDIR "metalio/e-ink/user"
#define MOS_RT_DATA_SUBDIR "data"
#define MOS_RT_ENABLED_MARKER ".enabled"

#define MOS_RT_MAX_APPS 64
#define MOS_RT_MAX_MANIFEST 16384
#define MOS_RT_MAX_ELF (8u * 1024u * 1024u)
#define MOS_RT_MAX_PACKAGE_BYTES (24u * 1024u * 1024u)
#define MOS_RT_MAX_ZIP_ENTRIES 512

/* One installed app, as seen by the registry. */
typedef struct {
    mos_app_info_t info;
    char entry[96];        /* ELF path relative to the app root */
    uint32_t permissions;  /* manifest permission bitmask */
    uint32_t intents;      /* validated optional intent handler declarations */
} mos_app_record_t;

/* ------------------------------------------------------------------ platform */

/* 1 = error, 2 = warn, 3 = info. Stable lines: start with "operation=". */
void mos_rt_log(int level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
#define RT_LOGE(fmt, ...) mos_rt_log(1, fmt, ##__VA_ARGS__)
#define RT_LOGW(fmt, ...) mos_rt_log(2, fmt, ##__VA_ARGS__)
#define RT_LOGI(fmt, ...) mos_rt_log(3, fmt, ##__VA_ARGS__)

void* mos_rt_alloc(size_t bytes);
void* mos_rt_alloc_exec(size_t bytes);
void mos_rt_free(void* ptr);
/* Write back D-cache / invalidate I-cache after filling executable memory. */
void mos_rt_sync_exec(void* base, size_t bytes);

const char* mos_rt_sd_root(void);
const char* mos_rt_language(void);
void mos_rt_display_size(int32_t* width, int32_t* height);

/* ------------------------------------------------------------------ paths */

bool mos_app_id_valid(const char* id);
/* Relative, inside-the-app path: no absolute, no "..", no backslashes. */
bool mos_path_valid_rel(const char* path);
bool mos_path_join(char* out, size_t cap, const char* root, const char* rel);
/* Re-check that `full` is lexically under `root` and (in host builds) that no
 * component from `root` to `full` is a symlink, so host tests cannot escape
 * through a symlink. On device FAT there are no symlinks, so the prefix check
 * is the same defence-in-depth used by the path resolvers. */
bool mos_path_contained_host(const char* root, const char* full);
bool mos_mkdir_p(const char* path);
int mos_rm_rf(const char* path);
bool mos_dir_exists(const char* path);

void mos_apps_root_path(char* out, size_t cap);
void mos_catalog_root_path(char* out, size_t cap);
void mos_app_root_path(char* out, size_t cap, const char* id);
void mos_app_data_path(char* out, size_t cap, const char* id);
void mos_shared_root_path(char* out, size_t cap);

/* Shared user area (the folder a PC sees over USB MSC). Apps reach it only
 * through a "user/" prefix; see USER-AREA.md. */
void mos_user_root_path(char* out, size_t cap);
/* True when `path` is "user" or starts with "user/". *rest (optional) points
 * at the part after the prefix ("" for the bare "user"). */
bool mos_path_user_prefix(const char* path, const char** rest);
/* Validate a user-area path and map it under mos_user_root_path(). `path`
 * includes the prefix. A bare "user" is accepted only with allow_root (for
 * directory calls), never for a file. Rejects "..", absolute paths, '\\',
 * empty segments and over-long paths; the result is re-checked to stay under
 * the root (defence in depth against a symlink escape).
 */
bool mos_path_user_resolve(char* out, size_t cap, const char* path, bool allow_root);
/* Permission gate for user-area access. `write` covers create/write/truncate/
 * rename/remove/dir_create. user-write implies user-read. */
bool mos_user_access(uint32_t permissions, bool write);

/* Whole-card read access, gated by "sd-read". Apps reach the SD root through
 * the reserved "sd" / "sd/..." prefix; writes are never allowed. */
bool mos_path_sd_prefix(const char* path, const char** rest);
bool mos_path_sd_resolve(char* out, size_t cap, const char* path, bool allow_root);
bool mos_sd_access(uint32_t permissions);

/* ------------------------------------------------------------- registry */

int mos_registry_scan(void);
int mos_registry_count(void);
const mos_app_record_t* mos_registry_at(int32_t index);
const mos_app_record_t* mos_registry_find(const char* id);

/* ------------------------------------------------------- install/remove */

int mos_pkg_install(const char* rel_path, char* err, size_t errlen);
int mos_pkg_remove(const char* id, bool keep_data, char* err, size_t errlen);

/* --------------------------------------------------------------- abi */

void mos_abi_init(void);
struct mos_api* mos_abi_table(void);
void mos_abi_set_ui_group(const struct mos_api* ui);
void mos_abi_bind_app(const char* id);
void mos_abi_release_app(void);
bool mos_abi_tasks_active(void);
void mos_abi_wait_tasks(uint32_t timeout_ms);
const mos_elf_symtab_t* mos_abi_symbol_table(void);

/* --------------------------------------------------------------- runtime */

void mos_runtime_set_crash(const char* reason);
/* True after api->exit(): the shell should return home and call mos_app_close(). */
bool mos_runtime_exit_requested(void);
void mos_runtime_latch_exit(void);

/* Shell hook (W3): installs the ui/text/canvas groups into the ABI table. */
void mos_runtime_set_ui_group(const struct mos_api* ui);

/* ABI-2 entry points implemented by the runtime; they enforce the manifest
 * permissions. */
bool mos_abi_secret_set(void* host, const char* key, const char* value);
bool mos_abi_secret_get(void* host, const char* key, char* out, uint32_t max_bytes);
bool mos_abi_secret_remove(void* host, const char* key);
uint32_t mos_abi_permissions(void);

/* Optional lifecycle forwarding; safe to call when no app is running. */
void mos_runtime_suspend(void);
void mos_runtime_resume(void);

#ifdef __cplusplus
}
#endif
