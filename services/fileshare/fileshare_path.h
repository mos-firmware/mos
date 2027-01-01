#pragma once
/* Pure string helpers for the file server. No ESP-IDF or filesystem calls, so
 * the host test can exercise them on a PC. */
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Decodes one URL query value ("+" = space, %XX). Rejects malformed escapes,
 * NUL and control bytes. Returns 0 on success, -1 on error. */
int fs_url_decode(const char* in, char* out, size_t cap);

/* True when `name` is a safe single path component: 1..200 bytes, no '/',
 * '\\', control bytes, and not "." or "..". */
bool fs_name_ok(const char* name);

/* Joins `root` with the absolute, normalized form of `in`:
 *   "/"        -> root
 *   "/a/./b"   -> root + "/a/b"
 *   "/../x"    -> -1 (escapes the root)
 * Also rejects empty segments with invalid bytes, components over 200 bytes,
 * and results that do not fit `cap`. Returns 0 on success, -1 on error. */
int fs_resolve(const char* root, const char* in, char* out, size_t cap);

/* JSON string escaping into `out` (with the surrounding quotes). Truncates at
 * `cap` and always NUL-terminates; returns the number of bytes written. */
int fs_json_escape(const char* in, char* out, size_t cap);

/* Path relative to root (leading '/'), for display: root "/sdcard" and
 * "/sdcard/Books/a.epub" -> "/Books/a.epub". Falls back to "/". */
void fs_relative(const char* root, const char* full, char* out, size_t cap);

#ifdef __cplusplus
}
#endif
