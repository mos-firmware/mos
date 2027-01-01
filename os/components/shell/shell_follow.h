#pragma once
/* Pure read-along helper (M5b). No LVGL, no file I/O, no session ownership.
 * shell_reader.c keeps UI/session/timer wiring and calls this API.
 *
 * Limitations (honest):
 *  - EPUB `spine` values are parsed and validated (nondecreasing/range) but
 *    read-along association stays disabled: P1-02 has not defined the
 *    spine-to-reading-chapter convention, so no seek is ever performed for EPUB.
 *  - `offset` is parsed and range-checked but not applied to the seek; seeks
 *    land on the chapter start (chapter-level only).
 *  - The 2 s polling timer and UI wiring live in shell_reader.c and are not
 *    exercised by the host preview, which only tests this pure helper. */
#include <stdbool.h>
#include <stddef.h>

#define SHELL_FOLLOW_MAX_CHAPTERS 128
#define SHELL_FOLLOW_PATH_MAX 512

typedef struct {
    char audio[SHELL_FOLLOW_PATH_MAX]; /* path relative to the book folder */
    int chapter;                      /* mapped text chapter, -1 if absent */
    int offset;                       /* mapped text offset, 0 default */
    int spine;                        /* mapped OPF spine, -1 if absent */
    bool has_chapter, has_offset, has_spine;
} shell_follow_chapter_t;

typedef struct {
    bool parse_ok;               /* book.json parsed successfully */
    bool has_epub;
    char epub[SHELL_FOLLOW_PATH_MAX]; /* as written in book.json */
    int chapter_count;
    shell_follow_chapter_t chapters[SHELL_FOLLOW_MAX_CHAPTERS];

    bool mapping_valid;          /* nondecreasing + in range */
    bool mapping_enabled;        /* safe to seek text now (txt + valid + mapped) */
    bool epub_pending;           /* valid spine map, reader support pending */
    bool associated;             /* epub resolves to the open book */
    char status[128];

    int active_audio_index;      /* chapter index for the playing audio, -1 if none */
    int text_chapter;            /* text chapter to seek, -1 if none */
} shell_follow_state_t;

/* Reset to a clean audio-only state. */
void shell_follow_reset(shell_follow_state_t* st);

/* Normalize a path: resolve user/... and sd/... to /sdcard/.../user/...,
 * collapse duplicate slashes, drop a trailing slash. */
void shell_follow_normalize(const char* in, char* out, size_t cap);

/* Normalized folder owning book.json, excluding chapter subdirectories. */
bool shell_follow_folder(const char* path, char out[SHELL_FOLLOW_PATH_MAX]);

/* Parse book.json (documented fields only). Missing/empty/malformed/unknown
 * version -> audio-only with a warning in st->status. */
void shell_follow_parse(const char* json, size_t len, shell_follow_state_t* st);

/* Associate: resolve st->epub and compare to open_book_path (normalized).
 * Sets st->associated. If not associated, mapping is disabled. */
void shell_follow_associate(shell_follow_state_t* st, const char* open_book_path);

/* Find the chapter index whose audio path matches session_path within
 * book_folder_path. Matching uses the full normalized relative path (not just
 * the basename), case-insensitive. Returns -1 when unmatched. */
int shell_follow_find_audio(const shell_follow_state_t* st,
                           const char* session_path,
                           const char* book_folder_path);

/* Decide the text chapter to seek for an audio chapter. -1 means no seek. */
int shell_follow_text_chapter(const shell_follow_state_t* st, int audio_index);

/* Convenience: recompute enabled/text_chapter for the given audio index. */
void shell_follow_update(shell_follow_state_t* st, int audio_index);