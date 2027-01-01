#pragma once
/* Page model and helpers for the built-in Web (M4a first slice).
 *
 * Pure C, allocation-free except for a temporary body buffer used while
 * fetching. No ESP-IDF/LVGL/vendor dependencies. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mos_net.h"
#include "web_html_parser.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Normalize an address-field entry into an absolute http(s) URL.
 * - Empty/whitespace input -> MOS_NET_ERR_ARG.
 * - An input without a scheme gets "https://" prepended.
 * - Only http/https are accepted; other schemes -> MOS_NET_ERR_DENIED.
 * - Policy (https anywhere, plain http only to private hosts) is enforced.
 * Returns MOS_NET_OK on success and writes a NUL-terminated URL to out. */
mos_net_err_t mos_web_normalize_url(const char* input, char* out, size_t cap);

/* Adapter seam: device supplies mos_net_fetch_get; host tests supply a fake. */
typedef mos_net_err_t (*mos_web_fetch_fn)(void* ctx, const char* url, uint32_t timeout_ms,
                                          mos_net_fetch_cancel_t* cancel,
                                          mos_net_fetch_data_cb_t cb, void* cb_ctx,
                                          mos_net_fetch_result_t* out);

/* Initialize a caller-owned page model over caller-owned storage. */
typedef struct {
    char* text;
    uint32_t text_cap;
    uint32_t text_len;
    mos_web_html_block_t* blocks;
    uint32_t block_cap;
    uint32_t block_count;
    mos_web_html_link_t* links;
    uint32_t link_cap;
    uint32_t link_count;
    mos_web_html_span_t* spans;
    uint32_t span_cap;
    uint32_t span_count;

    mos_web_html_document_t doc;
    mos_net_fetch_result_t result;

    char url[MOS_NET_FETCH_URL_MAX];
    bool loaded;
} mos_web_page_t;

void mos_web_page_init(mos_web_page_t* page, char* text, uint32_t text_cap,
                       mos_web_html_block_t* blocks, uint32_t block_cap,
                       mos_web_html_link_t* links, uint32_t link_cap,
                       mos_web_html_span_t* spans, uint32_t span_cap);

/* Fetch (via transport) + parse into page. Returns the fetch error
 * (MOS_NET_OK, MOS_NET_ERR_TOO_LARGE for a truncated prefix, or another
 * error). On TOO_LARGE the delivered prefix is still parsed. On other errors
 * the document is left empty and page->result describes the failure. */
mos_net_err_t mos_web_load(mos_web_page_t* page, const char* url, uint32_t timeout_ms,
                           mos_net_fetch_cancel_t* cancel,
                           mos_web_fetch_fn fetch, void* fetch_ctx,
                           mos_web_html_resolver_fn resolver, void* resolver_ctx);

/* As mos_web_load, and hands the received body (the prefix on TOO_LARGE) to
 * on_body on the fetching thread, after the text model is parsed and before
 * the body is freed. The site view builds its own document from it. */
typedef void (*mos_web_body_fn)(void* ctx, const mos_web_page_t* page, const char* body, size_t len);
mos_net_err_t mos_web_load_ex(mos_web_page_t* page, const char* url, uint32_t timeout_ms,
                              mos_net_fetch_cancel_t* cancel,
                              mos_web_fetch_fn fetch, void* fetch_ctx,
                              mos_web_html_resolver_fn resolver, void* resolver_ctx,
                              mos_web_body_fn on_body, void* body_ctx);

/* Clear the session cookie jar (call when Web exits). */
void mos_web_clear_session(void);

/* ---- M4b models ------------------------------------------------------- */

#define MOS_WEB_STACK_MAX 16
#define MOS_WEB_HISTORY_MAX 32
#define MOS_WEB_BOOKMARK_MAX 64

typedef struct {
    char url[MOS_NET_FETCH_URL_MAX];
    int page_index;
} mos_web_stack_entry_t;

typedef struct {
    char url[MOS_NET_FETCH_URL_MAX];
    char title[128];
} mos_web_history_item_t;

typedef struct {
    mos_web_stack_entry_t entries[MOS_WEB_STACK_MAX];
    int count;
    int cursor; /* current position in stack */
} mos_web_session_stack_t;

void mos_web_stack_init(mos_web_session_stack_t* s);
/* Push a new entry; evicts oldest when full. Returns false on NULL. */
bool mos_web_stack_push(mos_web_session_stack_t* s, const char* url, int page_index);
/* Move cursor back; returns false if at bottom. */
bool mos_web_stack_back(mos_web_session_stack_t* s);
/* Move cursor forward; returns false if at top. */
bool mos_web_stack_forward(mos_web_session_stack_t* s);
const mos_web_stack_entry_t* mos_web_stack_current(const mos_web_session_stack_t* s);
int mos_web_stack_count(const mos_web_session_stack_t* s);

/* History list (bounded, dedupe by URL, newest first). */
typedef struct { mos_web_history_item_t items[MOS_WEB_HISTORY_MAX]; int count; } mos_web_history_t;
void mos_web_history_init(mos_web_history_t* h);
bool mos_web_history_add(mos_web_history_t* h, const char* url, const char* title);
bool mos_web_history_remove(mos_web_history_t* h, int index);
void mos_web_history_clear(mos_web_history_t* h);
const mos_web_history_item_t* mos_web_history_get(const mos_web_history_t* h, int index);
int mos_web_history_count(const mos_web_history_t* h);

/* Bookmarks (bounded, dedupe by URL). */
typedef struct { mos_web_history_item_t items[MOS_WEB_BOOKMARK_MAX]; int count; } mos_web_bookmarks_t;
void mos_web_bookmarks_init(mos_web_bookmarks_t* b);
bool mos_web_bookmarks_add(mos_web_bookmarks_t* b, const char* url, const char* title);
bool mos_web_bookmarks_remove(mos_web_bookmarks_t* b, int index);
void mos_web_bookmarks_clear(mos_web_bookmarks_t* b);
int mos_web_bookmarks_count(const mos_web_bookmarks_t* b);
const mos_web_history_item_t* mos_web_bookmarks_get(const mos_web_bookmarks_t* b, int index);

/* Persistence round-trip for history (binary). */
size_t mos_web_history_serialize(const mos_web_history_t* h, void* buf, size_t cap);
int mos_web_history_deserialize(mos_web_history_t* h, const void* buf, size_t len);
size_t mos_web_bookmarks_serialize(const mos_web_bookmarks_t* b, void* buf, size_t cap);
int mos_web_bookmarks_deserialize(mos_web_bookmarks_t* b, const void* buf, size_t len);

/* Inline segments for one block: plain/link runs. link == -1 for plain text. */
typedef struct { uint32_t text_offset; uint32_t text_length; int link; bool openable; } mos_web_segment_t;
int mos_web_block_segments(const mos_web_html_document_t* doc, uint32_t block,
                           mos_web_segment_t* out, int cap);

#ifdef __cplusplus
}
#endif