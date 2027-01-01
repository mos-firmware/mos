#pragma once
/* Reading-context host service (P1-02).
 *
 * Two sides:
 *  - Native mReader/shell publishers call mos_reading_context_publish(),
 *    set_quote() and clear(). The runtime owns a small bounded store and copies
 *    the strings immediately; no caller pointers are retained.
 *  - Apps query through the public ABI field api->reading_context_get()
 *    (sdk/include/mos_api.h). The wrapper is permission/capability gated.
 *
 * Also exposes stable book-identity helpers for the optional sibling
 * <book>.book.json sidecar described in docs/USER-AREA-CONTRACT.md §6.
 * No LVGL or vendor types: safe to include from reader, shell, runtime and
 * host tests.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Native publisher update. Pointers are only valid during the call and are
 * copied into the store. NULL strings / negative numbers mean "unknown". */
typedef struct {
    const char* book_id;     /* NULL/"" unknown; must match the stable token grammar */
    const char* title;       /* NULL/"" unknown */
    const char* author;      /* NULL/"" unknown */
    const char* chapter_title; /* NULL/"" unknown */
    int32_t chapter_index;   /* 0-based reading chapter index; <0 unknown */
    int32_t page;            /* 1-based page inside the current reading chapter; <1 unknown */
    int64_t offset;          /* 0-based Unicode scalar offset in extracted chapter text; <0 unknown */
    int32_t percent_x10;     /* 0..1000 (0.1% units); outside range = unknown */
} mos_reading_context_update_t;

/* Native publisher hooks. Thread-safe; all copy data into the runtime store.
 *
 * publish() activates/updates the context. When the active book/position
 * changes it clears any previously supplied selected quote so a quote cannot
 * go stale across pages, chapters or books. Calling it with NULL is ignored.
 * set_quote(NULL) or set_quote("") clears the quote; it never activates a
 * closed context. clear() makes the store inactive and clears every field
 * including quote (call on close, failed open and before a book change).
 * revision strictly increases whenever the observable snapshot changes. */
/* Runtime boot only: initialize before any publisher/query task can run.
 * Failure leaves capability unavailable; publishers then safely do nothing. */
bool mos_reading_context_init(void);
bool mos_reading_context_ready(void);

void mos_reading_context_publish(const mos_reading_context_update_t* update);
void mos_reading_context_set_quote(const char* quote);
void mos_reading_context_clear(void);

/* Copy the current owned snapshot into caller storage. Validates out/out_size
 * and out->struct_size/out->version exactly as the ABI wrapper does:
 *   MOS_OK               snapshot copied (inspect MOS_READING_CTX_ACTIVE)
 *   MOS_ERR_INVALID      NULL out, short/non-matching buffer/size
 *   MOS_ERR_UNSUPPORTED  out->version is not MOS_READING_CONTEXT_VERSION
 * Invalid calls do not modify the caller buffer. The runtime ABI wrapper adds
 * the permission/capability gate before calling this helper. */
mos_result_t mos_reading_context_copy(mos_reading_context_t* out, uint32_t out_size);

/* Optional stable sidecar identity: <book_path>.book.json. */
typedef struct {
    bool has_id;   /* true when book_id holds a valid sidecar token */
    bool has_title; /* true when the sidecar supplied a non-empty title */
    bool has_author;
    bool truncated; /* a bounded title/author string was truncated */
    char book_id[MOS_READING_CONTEXT_BOOK_ID_MAX + 1];
    char title[MOS_READING_CONTEXT_TITLE_MAX + 1];
    char author[MOS_READING_CONTEXT_AUTHOR_MAX + 1];
} mos_reading_identity_t;

/* Read/validate the sibling sidecar. Never writes or removes anything.
 * Missing, malformed, invalid-token or unsupported-version sidecars return
 * false with out->has_id == false. */
bool mos_reading_identity_read(const char* book_path, mos_reading_identity_t* out);

/* Read the sibling sidecar; when it is absent and book_path is inside the
 * canonical user/books area, safely persist one new collision-checked opaque
 * book_id. Existing sidecars (valid or malformed) are never rewritten, the
 * book is never touched, and any write/rename failure leaves identity unknown
 * (returns false). Books outside user/books with no sidecar remain unknown. */
bool mos_reading_identity_ensure(const char* book_path, mos_reading_identity_t* out);

#ifdef __cplusplus
}
#endif
