#pragma once
/* Bounded, link-aware HTML parser/model for the built-in Web (P2-11b).
 *
 * Reader keeps its stock streaming parser; this module is the parser handed to
 * the Web screens (P2-11c): plain text blocks in document order, ordered link
 * targets resolved by the caller's injected resolver, and UTF-8 byte spans
 * that map visible text back to each link for tap hit-testing. It never
 * fetches or decodes images: <img alt> is emitted as ordinary text.
 *
 * The parser is pure C and allocation-free: the caller supplies the document
 * arena/arrays and the parser state. No exceptions, no vendor/IDF/LVGL types.
 * See docs/WEB-PARSER.md for the full contract.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed limits; all are enforced before writing. */
#define MOS_WEB_HTML_INPUT_MAX (1024u * 1024u) /* accepted HTML bytes */
#define MOS_WEB_HTML_TEXT_MAX (512u * 1024u)   /* emitted UTF-8 text bytes */
#define MOS_WEB_HTML_BLOCKS_MAX 2048u
#define MOS_WEB_HTML_LINKS_MAX 256u
#define MOS_WEB_HTML_SPANS_MAX 4096u
#define MOS_WEB_HTML_LINK_URL_MAX 768u /* resolved canonical target, incl. NUL */
#define MOS_WEB_HTML_HREF_MAX 1024u    /* decoded href / alt scratch cap */
#define MOS_WEB_HTML_TAG_MAX 4096u     /* tag/comment/declaration scratch cap */

/* Block flags. heading_level (1..6) is separate; 0 = normal paragraph. */
#define MOS_WEB_HTML_BLOCK_LIST_ITEM 0x0001u
#define MOS_WEB_HTML_BLOCK_LIST_ORDERED 0x0002u
#define MOS_WEB_HTML_BLOCK_QUOTE 0x0004u
#define MOS_WEB_HTML_BLOCK_PRE 0x0008u

/* Document flags. */
#define MOS_WEB_HTML_DOC_TRUNCATED_INPUT 0x0001u  /* input cap hit; prefix parsed */
#define MOS_WEB_HTML_DOC_TRUNCATED_OUTPUT 0x0002u /* text/block/link/span cap hit */

typedef enum {
    /* Link target resolved to a canonical absolute http/https URL (fragment
     * stripped) and stored in url[]. */
    MOS_WEB_HTML_LINK_OK = 0,
    /* A scheme/policy refusal: non-http(s) scheme, public plain HTTP, etc. */
    MOS_WEB_HTML_LINK_DENIED = 1,
    /* Malformed, unresolvable, missing resolver/base, or an invalid result. */
    MOS_WEB_HTML_LINK_INVALID = 2,
    /* href (or resolved target) exceeds the fixed cap. */
    MOS_WEB_HTML_LINK_TOO_LONG = 3,
} mos_web_html_link_status_t;

/* Resolve `href` (raw decoded attribute text) against `base_url` into `out`.
 * The implementation must write a NUL-terminated canonical absolute http/https
 * URL without a fragment and return MOS_WEB_HTML_LINK_OK; otherwise it must
 * return a non-OK status (the parser clears url). P2-11c should call
 * mos_net_fetch_resolve_link() here. The parser passes a scratch capacity of
 * LINK_URL_MAX + HREF_MAX so over-long results can be classified as TOO_LONG;
 * an OK result that still contains a fragment is stripped defensively, and
 * anything that is not an http/https URL without control/space bytes is
 * INVALID. No fetch is performed. */
typedef mos_web_html_link_status_t (*mos_web_html_resolver_fn)(
    void* ctx, const char* base_url, const char* href, char* out, size_t out_cap);

typedef struct {
    const char* base_url; /* absolute page URL (final_url from the fetch) */
    mos_web_html_resolver_fn resolve_link;
    void* resolver_ctx;
} mos_web_html_options_t;

typedef struct {
    uint32_t text_offset;   /* offset into document text arena */
    uint32_t text_length;   /* UTF-8 bytes */
    uint16_t flags;         /* MOS_WEB_HTML_BLOCK_* */
    uint8_t heading_level;  /* 0 = paragraph, 1..6 = h1..h6 */
    uint8_t list_depth;     /* nesting depth at block start, 0 = not in a list */
} mos_web_html_block_t;

typedef struct {
    uint32_t block;        /* block index */
    uint32_t text_offset;  /* UTF-8 byte offset inside block text */
    uint32_t text_length;  /* UTF-8 byte length of this span */
    uint16_t link;         /* link index */
    uint16_t reserved;
} mos_web_html_span_t;

typedef struct {
    char url[MOS_WEB_HTML_LINK_URL_MAX]; /* canonical target; "" unless status OK */
    uint32_t first_span;                 /* first entry in document spans[] */
    uint16_t span_count;                 /* contiguous spans for this link */
    uint8_t status;                      /* mos_web_html_link_status_t */
    uint8_t reserved;
} mos_web_html_link_t;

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
    uint32_t flags; /* MOS_WEB_HTML_DOC_* */
} mos_web_html_document_t;

typedef enum {
    MOS_WEB_HTML_MODE_TEXT = 0,
    MOS_WEB_HTML_MODE_TAG,
    MOS_WEB_HTML_MODE_COMMENT,
    MOS_WEB_HTML_MODE_CDATA,
    MOS_WEB_HTML_MODE_SKIP,
} mos_web_html_mode_t;

/* Streaming parser state. Treat the fields as private; the size is fixed and
 * the struct can live in PSRAM/heap or on a worker stack (about 8.5 KiB). */
typedef struct {
    mos_web_html_document_t* doc;
    mos_web_html_resolver_fn resolve_link;
    void* resolver_ctx;
    char base_url[MOS_WEB_HTML_LINK_URL_MAX];
    bool base_valid;

    char pending_url[MOS_WEB_HTML_LINK_URL_MAX];
    char attr_value[MOS_WEB_HTML_HREF_MAX]; /* decoded href/alt scratch */
    char resolve_scratch[MOS_WEB_HTML_LINK_URL_MAX + MOS_WEB_HTML_HREF_MAX];
    uint8_t pending_status;
    bool link_open;
    bool link_recorded;
    uint16_t link_index;

    char tag[MOS_WEB_HTML_TAG_MAX];
    uint32_t tag_len;
    bool tag_started;
    bool tag_overflow;
    char tag_quote;

    char entity[24];
    uint8_t entity_len;

    char skip_close[32];
    uint8_t skip_close_len;
    uint8_t skip_match;
    bool skip_confirm;

    uint32_t input_bytes;
    bool input_full;
    bool halted;
    bool finished;
    bool in_head;
    uint8_t mode;
    uint8_t comment_dashes;
    uint8_t cdata_pending;

    uint8_t heading_level;
    uint8_t pre_depth;
    uint8_t quote_depth;
    uint8_t list_depth;
    uint8_t li_depth;
    bool list_ordered[8];

    bool block_open;
    uint32_t block_index;
    uint32_t block_text_start;
    bool last_space;
    bool last_newline;
} mos_web_html_parser_t;

/* Bind a zeroed document to caller-owned storage. Arrays may be NULL only when
 * their capacity is 0; caps are clamped to the fixed maxima above. */
void mos_web_html_document_init(mos_web_html_document_t* doc, char* text, uint32_t text_cap,
                                mos_web_html_block_t* blocks, uint32_t block_cap,
                                mos_web_html_link_t* links, uint32_t link_cap,
                                mos_web_html_span_t* spans, uint32_t span_cap);

/* Initialize a parser over `doc` (already initialized). `options` may be NULL
 * (then every link is marked INVALID). The base URL and resolver are copied.
 * Returns false for NULL parser/doc. */
bool mos_web_html_parser_init(mos_web_html_parser_t* parser, mos_web_html_document_t* doc,
                              const mos_web_html_options_t* options);

/* Feed the next HTML chunk. Data past MOS_WEB_HTML_INPUT_MAX is ignored and
 * sets DOC_TRUNCATED_INPUT. Safe for NULL/zero-length input and after
 * truncation; malformed/truncated markup never fails the call. */
void mos_web_html_parser_feed(mos_web_html_parser_t* parser, const void* data, size_t size);

/* Finish the stream: flush a trailing entity as literal text, close the open
 * block and finalize link spans. Safe to call once; a second call is a no-op. */
void mos_web_html_parser_finish(mos_web_html_parser_t* parser);

/* Link hit-testing: returns the ordered link index containing UTF-8 byte
 * `byte_offset` of block `block`, or -1. Offsets are 0-based from the block's
 * first byte; text_length is a byte length and the end offset is exclusive. */
int mos_web_html_link_at(const mos_web_html_document_t* doc, uint32_t block,
                         uint32_t byte_offset);

#ifdef __cplusplus
}
#endif
