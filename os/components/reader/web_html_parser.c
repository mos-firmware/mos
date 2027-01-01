/* Bounded link-aware HTML parser/model for the built-in Web (P2-11b).
 *
 * Adapted from the Reader's stock streaming parser rules (whitespace collapse,
 * basic named + numeric entities, block/heading/list boundaries, bounded tag
 * and entity buffers) with link spans, image alt text and a caller-injected
 * URL resolver added. Pure C: no allocation, no exceptions, no ESP-IDF, no
 * LVGL/vendor headers; the model lives in caller-owned storage. */
#include "web_html_parser.h"

#include <string.h>

/* ------------------------------------------------------------------------- */
/* Small ASCII helpers                                                       */

static int AsciiLower(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A' + 'a';
    return c;
}

static bool AsciiSpace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static bool AsciiAlpha(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool NameEquals(const char* a, size_t alen, const char* want) {
    size_t i = 0;
    for (; i < alen; ++i) {
        if (want[i] == '\0' ||
            AsciiLower((unsigned char)a[i]) != (unsigned char)want[i]) {
            return false;
        }
    }
    return want[i] == '\0';
}

/* ------------------------------------------------------------------------- */
/* Entity decoding (basic named entities + decimal/hex numeric references)   */

static int HexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static const char* NamedEntity(const char* name, size_t len) {
    struct Pair {
        const char* name;
        const char* text;
    };
    static const struct Pair kEntities[] = {
        {"amp", "&"},       {"lt", "<"},        {"gt", ">"},
        {"quot", "\""},     {"apos", "'"},      {"nbsp", " "},
        {"mdash", "\xE2\x80\x94"}, {"ndash", "\xE2\x80\x93"},
        {"hellip", "\xE2\x80\xA6"}, {"copy", "\xC2\xA9"},
        {"reg", "\xC2\xAE"}, {"trade", "\xE2\x84\xA2"},
        {"laquo", "\xC2\xAB"}, {"raquo", "\xC2\xBB"},
        {"lsquo", "\xE2\x80\x98"}, {"rsquo", "\xE2\x80\x99"},
        {"ldquo", "\xE2\x80\x9C"}, {"rdquo", "\xE2\x80\x9D"},
        {"middot", "\xC2\xB7"}, {"bull", "\xE2\x80\xA2"},
        {"times", "\xC3\x97"}, {"divide", "\xC3\xB7"},
        {"deg", "\xC2\xB0"}, {"euro", "\xE2\x82\xAC"},
        {"pound", "\xC2\xA3"}, {"yen", "\xC2\xA5"},
        {"sect", "\xC2\xA7"}, {"para", "\xC2\xB6"},
        {"plusmn", "\xC2\xB1"}, {"frac12", "\xC2\xBD"},
        {"frac14", "\xC2\xBC"}, {"frac34", "\xC2\xBE"},
    };
    for (size_t i = 0; i < sizeof(kEntities) / sizeof(kEntities[0]); ++i) {
        if (NameEquals(name, len, kEntities[i].name)) return kEntities[i].text;
    }
    return NULL;
}

/* Decodes into out (size out_size, always NUL-terminated). Sets *overflow when
 * the decoded result would not fit. Later bytes may be omitted on overflow. */
static size_t DecodeEntities(const char* in, size_t in_len, char* out, size_t out_size,
                             bool* overflow) {
    size_t o = 0;
    if (out_size == 0) {
        if (overflow != NULL) *overflow = true;
        return 0;
    }
    const size_t limit = out_size - 1;
    for (size_t i = 0; i < in_len; ++i) {
        if (in[i] != '&') {
            if (o >= limit) {
                if (overflow != NULL) *overflow = true;
                break;
            }
            out[o++] = in[i];
            continue;
        }
        size_t semi = i + 1;
        while (semi < in_len && semi - i <= 16 && in[semi] != ';') ++semi;
        if (semi >= in_len || semi - i > 16 || in[semi] != ';') {
            if (o >= limit) {
                if (overflow != NULL) *overflow = true;
                break;
            }
            out[o++] = '&';
            continue;
        }
        const char* ent = in + i + 1;
        const size_t elen = semi - i - 1;
        const char* named = NamedEntity(ent, elen);
        if (named != NULL) {
            const size_t n = strlen(named);
            if (o + n > limit) {
                if (overflow != NULL) *overflow = true;
                break;
            }
            memcpy(out + o, named, n);
            o += n;
            i = semi;
            continue;
        }
        if (elen > 0 && ent[0] == '#') {
            const bool hex = elen > 1 && (ent[1] == 'x' || ent[1] == 'X');
            const char* p = ent + (hex ? 2 : 1);
            const size_t digits = elen - (hex ? 2 : 1);
            unsigned long code = 0;
            bool ok = digits > 0;
            for (size_t d = 0; ok && d < digits; ++d) {
                const int v = hex ? HexDigit(p[d]) : (p[d] >= '0' && p[d] <= '9' ? p[d] - '0' : -1);
                if (v < 0 || code > 0x10FFFF) {
                    ok = false;
                    break;
                }
                code = code * (hex ? 16 : 10) + (unsigned long)v;
            }
            if (!ok) {
                if (o >= limit) {
                    if (overflow != NULL) *overflow = true;
                    break;
                }
                out[o++] = '?';
                i = semi;
                continue;
            }
            char utf8[4];
            size_t n = 0;
            if (code > 0 && code < 128) {
                utf8[n++] = (char)code;
            } else if (code >= 128 && code <= 0x7FF) {
                utf8[n++] = (char)(0xC0 | (code >> 6));
                utf8[n++] = (char)(0x80 | (code & 0x3F));
            } else if (code >= 0x800 && code <= 0xFFFF && !(code >= 0xD800 && code <= 0xDFFF)) {
                utf8[n++] = (char)(0xE0 | (code >> 12));
                utf8[n++] = (char)(0x80 | ((code >> 6) & 0x3F));
                utf8[n++] = (char)(0x80 | (code & 0x3F));
            } else if (code > 0xFFFF && code <= 0x10FFFF) {
                utf8[n++] = (char)(0xF0 | (code >> 18));
                utf8[n++] = (char)(0x80 | ((code >> 12) & 0x3F));
                utf8[n++] = (char)(0x80 | ((code >> 6) & 0x3F));
                utf8[n++] = (char)(0x80 | (code & 0x3F));
            } else {
                utf8[n++] = '?';
            }
            if (o + n > limit) {
                if (overflow != NULL) *overflow = true;
                break;
            }
            memcpy(out + o, utf8, n);
            o += n;
            i = semi;
            continue;
        }
        /* Unknown named entity: copy the literal text through ';'. */
        if (o + (semi - i) + 1 > limit) {
            if (overflow != NULL) *overflow = true;
            break;
        }
        memcpy(out + o, in + i, semi - i + 1);
        o += semi - i + 1;
        i = semi;
    }
    out[o] = '\0';
    return o;
}

static size_t Utf8SafeTruncate(const char* s, size_t n) {
    if (n == 0) return 0;
    size_t i = n;
    size_t cont = 0;
    while (i > 0 && (s[i - 1] & 0xC0) == 0x80) {
        --i;
        ++cont;
    }
    if (i == 0) return n;
    const unsigned char lead = (unsigned char)s[i - 1];
    size_t need = 1;
    if ((lead & 0xE0) == 0xC0) need = 2;
    else if ((lead & 0xF0) == 0xE0) need = 3;
    else if ((lead & 0xF8) == 0xF0) need = 4;
    if (cont + 1 < need) return i - 1;
    return n;
}

/* ------------------------------------------------------------------------- */
/* Tag helpers                                                               */

/* Finds an attribute by exact case-insensitive name. Returns whether present
 * (boolean attributes count as present with an empty value). The decoded value
 * is NUL-terminated; *overflow reports a value that did not fit out_cap. */
static bool TagFindAttr(const char* t, size_t n, const char* want, char* out, size_t out_cap,
                        bool* overflow) {
    size_t i = 0;
    while (i < n && AsciiSpace((unsigned char)t[i])) ++i;
    if (i < n && t[i] == '/') ++i;
    while (i < n && AsciiSpace((unsigned char)t[i])) ++i;
    while (i < n && !AsciiSpace((unsigned char)t[i]) && t[i] != '/') ++i;
    while (i < n) {
        while (i < n && (AsciiSpace((unsigned char)t[i]) || t[i] == '/')) ++i;
        if (i >= n) break;
        const size_t ns = i;
        while (i < n && !AsciiSpace((unsigned char)t[i]) && t[i] != '=' && t[i] != '/') ++i;
        const size_t ne = i;
        while (i < n && AsciiSpace((unsigned char)t[i])) ++i;
        bool has_value = false;
        size_t vs = 0, ve = 0;
        if (i < n && t[i] == '=') {
            has_value = true;
            ++i;
            while (i < n && AsciiSpace((unsigned char)t[i])) ++i;
            if (i < n && (t[i] == '"' || t[i] == '\'')) {
                const char q = t[i++];
                vs = i;
                while (i < n && t[i] != q) ++i;
                ve = i;
                if (i < n) ++i;
            } else {
                vs = i;
                while (i < n && !AsciiSpace((unsigned char)t[i])) ++i;
                ve = i;
            }
        }
        if (ne > ns && NameEquals(t + ns, ne - ns, want)) {
            if (!has_value) {
                out[0] = '\0';
                if (overflow != NULL) *overflow = false;
                return true;
            }
            bool ov = false;
            DecodeEntities(t + vs, ve - vs, out, out_cap, &ov);
            if (overflow != NULL) *overflow = ov;
            return true;
        }
    }
    return false;
}

static bool TagEndsWithSlash(const char* t, size_t n) {
    while (n > 0 && AsciiSpace((unsigned char)t[n - 1])) --n;
    return n > 0 && t[n - 1] == '/';
}

/* XML-style self-closing (a slash after whitespace or a closing quote); an
 * unquoted href ending in "/" keeps its slash, as in HTML. */
static bool TagSelfClosing(const char* t, size_t n) {
    while (n > 0 && AsciiSpace((unsigned char)t[n - 1])) --n;
    if (n == 0 || t[n - 1] != '/') return false;
    if (n == 1) return true;
    const char prev = t[n - 2];
    return AsciiSpace((unsigned char)prev) || prev == '"' || prev == '\'';
}

static bool IsHeadingName(const char* name, uint8_t* level) {
    if (name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && name[2] == '\0') {
        if (level != NULL) *level = (uint8_t)(name[1] - '0');
        return true;
    }
    return false;
}

static bool IsBlockBreakTag(const char* name) {
    static const char* const kBlocks[] = {
        "p",      "div",     "section", "article", "header",    "footer", "aside",
        "nav",    "main",    "tr",      "td",      "th",        "table",  "thead",
        "tbody",  "tfoot",   "dl",      "dt",      "dd",        "figure", "figcaption",
        "address","center",  "details", "summary", "menu",      "search",
    };
    for (size_t i = 0; i < sizeof(kBlocks) / sizeof(kBlocks[0]); ++i) {
        if (strcmp(name, kBlocks[i]) == 0) return true;
    }
    return false;
}

static bool IsSkipTag(const char* name) {
    static const char* const kSkip[] = {
        "script",  "style",    "title",    "textarea", "template", "svg",
        "math",    "canvas",   "iframe",   "object",   "video",    "audio",
        "form",    "select",   "option",   "optgroup", "button",   "label",
        "fieldset","legend",   "datalist", "output",   "progress", "meter",
        "map",     "frameset", "noframes", "applet",
    };
    for (size_t i = 0; i < sizeof(kSkip) / sizeof(kSkip[0]); ++i) {
        if (strcmp(name, kSkip[i]) == 0) return true;
    }
    return false;
}

static bool IsHeadAllowedTag(const char* name) {
    static const char* const kHead[] = {
        "head", "base", "basefont", "bgsound", "link", "meta", "title",
        "style", "script", "noscript", "template", "object", "param",
        "source", "track",
    };
    for (size_t i = 0; i < sizeof(kHead) / sizeof(kHead[0]); ++i) {
        if (strcmp(name, kHead[i]) == 0) return true;
    }
    return false;
}

/* ------------------------------------------------------------------------- */
/* Output capacity, blocks, links and spans                                  */

static void TruncateOutput(mos_web_html_parser_t* p) {
    p->doc->flags |= MOS_WEB_HTML_DOC_TRUNCATED_OUTPUT;
    p->halted = true;
}

static bool LinkSpanNeedsNew(const mos_web_html_parser_t* p) {
    const mos_web_html_document_t* d = p->doc;
    if (d->span_count == 0) return true;
    const mos_web_html_span_t* s = &d->spans[d->span_count - 1];
    if (s->link != p->link_index || s->block != p->block_index) return true;
    const uint32_t cur = d->text_len - p->block_text_start;
    return (uint64_t)s->text_offset + s->text_length != cur;
}

/* Checks all capacity that appending one text byte requires. */
static bool CheckTextCapacity(mos_web_html_parser_t* p, bool new_block) {
    mos_web_html_document_t* d = p->doc;
    if (d->text_len >= d->text_cap) {
        TruncateOutput(p);
        return false;
    }
    if (new_block && d->block_count >= d->block_cap) {
        TruncateOutput(p);
        return false;
    }
    if (p->link_open) {
        if (!p->link_recorded && d->link_count >= d->link_cap) {
            TruncateOutput(p);
            return false;
        }
        if (new_block || !p->link_recorded || LinkSpanNeedsNew(p)) {
            if (d->span_count >= d->span_cap) {
                TruncateOutput(p);
                return false;
            }
        }
    }
    return true;
}

static void BeginBlock(mos_web_html_parser_t* p) {
    mos_web_html_document_t* d = p->doc;
    const uint32_t idx = d->block_count++;
    p->block_index = idx;
    p->block_text_start = d->text_len;
    p->block_open = true;
    p->last_space = true;
    p->last_newline = false;
    mos_web_html_block_t* b = &d->blocks[idx];
    b->text_offset = d->text_len;
    b->text_length = 0;
    b->flags = 0;
    if (p->li_depth > 0) b->flags |= MOS_WEB_HTML_BLOCK_LIST_ITEM;
    if (p->li_depth > 0 && p->list_depth > 0 &&
        p->list_ordered[p->list_depth - 1]) {
        b->flags |= MOS_WEB_HTML_BLOCK_LIST_ORDERED;
    }
    if (p->quote_depth > 0) b->flags |= MOS_WEB_HTML_BLOCK_QUOTE;
    if (p->pre_depth > 0) b->flags |= MOS_WEB_HTML_BLOCK_PRE;
    b->heading_level = p->heading_level;
    b->list_depth = p->list_depth;
}

static void EndBlock(mos_web_html_parser_t* p) {
    if (!p->block_open) return;
    mos_web_html_document_t* d = p->doc;
    const uint32_t idx = p->block_index;
    const uint32_t start = p->block_text_start;
    uint32_t end = d->text_len;
    mos_web_html_block_t* b = &d->blocks[idx];
    if ((b->flags & MOS_WEB_HTML_BLOCK_PRE) == 0) {
        uint32_t max_span_end = 0;
        for (uint32_t i = d->span_count; i > 0; --i) {
            const mos_web_html_span_t* s = &d->spans[i - 1];
            if (s->block != idx) break;
            const uint32_t e = s->text_offset + s->text_length;
            if (e > max_span_end) max_span_end = e;
        }
        uint32_t trimmed = end;
        while (trimmed > start &&
               (d->text[trimmed - 1] == ' ' || d->text[trimmed - 1] == '\n')) {
            --trimmed;
        }
        if (trimmed - start < max_span_end) trimmed = start + max_span_end;
        end = trimmed;
        d->text_len = end;
    }
    uint32_t len = end - start;
    if (len == 0) {
        /* No non-space text ever reached this block; do not publish it. */
        d->block_count--;
    } else {
        b->text_length = len;
    }
    p->block_open = false;
    p->last_space = true;
    p->last_newline = false;
}

/* Adds the link entry on first linked text and records/extends a span. */
static void RecordLinkByte(mos_web_html_parser_t* p) {
    mos_web_html_document_t* d = p->doc;
    if (!p->link_recorded) {
        const uint32_t idx = d->link_count++;
        mos_web_html_link_t* l = &d->links[idx];
        memset(l, 0, sizeof(*l));
        memcpy(l->url, p->pending_url, sizeof(l->url));
        l->status = p->pending_status;
        l->first_span = d->span_count;
        l->span_count = 0;
        p->link_recorded = true;
        p->link_index = (uint16_t)idx;
    }
    const uint32_t local = d->text_len - p->block_text_start - 1;
    if (d->span_count > 0) {
        mos_web_html_span_t* last = &d->spans[d->span_count - 1];
        if (last->link == p->link_index && last->block == p->block_index &&
            (uint64_t)last->text_offset + last->text_length == local) {
            last->text_length++;
            return;
        }
    }
    mos_web_html_span_t* s = &d->spans[d->span_count++];
    s->block = p->block_index;
    s->text_offset = local;
    s->text_length = 1;
    s->link = p->link_index;
    s->reserved = 0;
    d->links[p->link_index].span_count =
        (uint16_t)(d->span_count - d->links[p->link_index].first_span);
}

static void AppendTextByte(mos_web_html_parser_t* p, unsigned char c) {
    if (p->halted) return;
    if (c == 0) return;
    const bool pre = p->pre_depth > 0;
    if (c == '\r') return;
    if (!pre) {
        if (c == '\n' || c == '\t' || c == '\f' || c == '\v') c = ' ';
    }
    if (!p->block_open) {
        if (AsciiSpace(c)) return; /* no leading whitespace at a block start */
        if (!CheckTextCapacity(p, true)) return;
        BeginBlock(p);
    } else {
        if (!pre && c == ' ' && p->last_space) return;
        if (!CheckTextCapacity(p, false)) return;
    }
    p->doc->text[p->doc->text_len++] = (char)c;
    p->last_space = (c == ' ');
    p->last_newline = (c == '\n');
    if (p->link_open) RecordLinkByte(p);
}

static void AppendLineBreak(mos_web_html_parser_t* p) {
    if (p->halted || !p->block_open || p->last_newline) return;
    if (!CheckTextCapacity(p, false)) return;
    p->doc->text[p->doc->text_len++] = '\n';
    p->last_space = true;
    p->last_newline = true;
    if (p->link_open) RecordLinkByte(p);
}

/* ------------------------------------------------------------------------- */
/* URL resolution and link lifecycle                                         */

static bool UrlSchemeHttp(const char* u) {
    if (u == NULL) return false;
    return NameEquals(u, 7, "http://") || NameEquals(u, 8, "https://");
}

static void OpenLink(mos_web_html_parser_t* p, const char* tag, size_t tag_len) {
    if (p->link_open) {
        p->link_open = false;
        p->link_recorded = false;
    }
    char* href = p->attr_value;
    bool overflow = false;
    if (!TagFindAttr(tag, tag_len, "href", href, sizeof(p->attr_value), &overflow)) {
        p->pending_url[0] = '\0';
        return; /* <a> without href is ordinary text, not a link */
    }
    p->link_open = true;
    p->link_recorded = false;
    p->pending_url[0] = '\0';
    if (overflow) {
        p->pending_status = MOS_WEB_HTML_LINK_TOO_LONG;
        return;
    }
    /* HTML URL attributes ignore surrounding ASCII whitespace. */
    size_t hlen = strlen(href);
    while (hlen > 0 && AsciiSpace((unsigned char)href[hlen - 1])) href[--hlen] = '\0';
    while (*href != '\0' && AsciiSpace((unsigned char)*href)) ++href;
    if (p->resolve_link == NULL || !p->base_valid) {
        p->pending_status = MOS_WEB_HTML_LINK_INVALID;
        return;
    }
    char* const scratch = p->resolve_scratch;
    scratch[0] = '\0';
    mos_web_html_link_status_t st =
        p->resolve_link(p->resolver_ctx, p->base_url, href, scratch, sizeof(p->resolve_scratch));
    if (st != MOS_WEB_HTML_LINK_OK) {
        if (st != MOS_WEB_HTML_LINK_DENIED && st != MOS_WEB_HTML_LINK_INVALID &&
            st != MOS_WEB_HTML_LINK_TOO_LONG) {
            st = MOS_WEB_HTML_LINK_INVALID;
        }
        p->pending_status = (uint8_t)st;
        return;
    }
    scratch[sizeof(p->resolve_scratch) - 1] = '\0';
    size_t len = strnlen(scratch, sizeof(p->resolve_scratch));
    if (len == 0 || len >= sizeof(p->resolve_scratch)) {
        p->pending_status = MOS_WEB_HTML_LINK_INVALID;
        return;
    }
    /* Defensive: strip any fragment a resolver failed to remove. */
    char* hash = strchr(scratch, '#');
    if (hash != NULL) *hash = '\0';
    len = strlen(scratch);
    if (len == 0 || !UrlSchemeHttp(scratch)) {
        p->pending_status = MOS_WEB_HTML_LINK_INVALID;
        return;
    }
    if (len >= sizeof(p->pending_url)) {
        p->pending_status = MOS_WEB_HTML_LINK_TOO_LONG;
        return;
    }
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)scratch[i];
        if (c <= 0x20 || c == 0x7F) {
            p->pending_status = MOS_WEB_HTML_LINK_INVALID;
            return;
        }
    }
    memcpy(p->pending_url, scratch, len + 1);
    p->pending_status = MOS_WEB_HTML_LINK_OK;
}

static void CloseLink(mos_web_html_parser_t* p) {
    p->link_open = false;
    p->link_recorded = false;
    p->pending_url[0] = '\0';
}

/* ------------------------------------------------------------------------- */
/* Text / CDATA / comment / skip / tag state machine                         */

static void ProcessTag(mos_web_html_parser_t* p);

static void TextProcess(mos_web_html_parser_t* p, unsigned char c);

static void EmitLiteral(mos_web_html_parser_t* p, unsigned char c) {
    if (p->in_head) return;
    AppendTextByte(p, c);
}

static void EmitAlternateText(mos_web_html_parser_t* p, const char* tag, size_t tag_len) {
    if (p->halted || p->in_head) return;
    char* alt = p->attr_value;
    bool overflow = false;
    if (!TagFindAttr(tag, tag_len, "alt", alt, sizeof(p->attr_value), &overflow)) return;
    size_t len = strlen(alt);
    if (overflow) len = Utf8SafeTruncate(alt, len);
    while (len > 0 && AsciiSpace((unsigned char)alt[len - 1])) --len;
    size_t first = 0;
    while (first < len && AsciiSpace((unsigned char)alt[first])) ++first;
    for (size_t i = first; i < len && !p->halted; ++i) {
        AppendTextByte(p, (unsigned char)alt[i]);
    }
}

static void StartSkip(mos_web_html_parser_t* p, const char* name) {
    p->skip_close[0] = '<';
    p->skip_close[1] = '/';
    size_t n = 2;
    for (size_t i = 0; name[i] != '\0' && n < sizeof(p->skip_close) - 1; ++i) {
        p->skip_close[n++] = (char)AsciiLower((unsigned char)name[i]);
    }
    p->skip_close[n] = '\0';
    p->skip_close_len = (uint8_t)n;
    p->skip_match = 0;
    p->skip_confirm = false;
    p->mode = MOS_WEB_HTML_MODE_SKIP;
}

static void SkipByte(mos_web_html_parser_t* p, unsigned char c) {
    if (p->skip_confirm) {
        if (c == '>') {
            p->mode = MOS_WEB_HTML_MODE_TEXT;
            p->skip_confirm = false;
            p->skip_match = 0;
            return;
        }
        if (AsciiSpace(c) || c == '/') return;
        p->skip_confirm = false;
        p->skip_match = (c == '<') ? 1 : 0;
        return;
    }
    if (p->skip_match < p->skip_close_len &&
        (unsigned char)AsciiLower((unsigned char)p->skip_close[p->skip_match]) ==
            (unsigned char)AsciiLower((unsigned char)c)) {
        ++p->skip_match;
        if (p->skip_match == p->skip_close_len) {
            p->skip_confirm = true;
            p->skip_match = 0;
        }
        return;
    }
    p->skip_match = (c == '<') ? 1 : 0;
}

static void CommentByte(mos_web_html_parser_t* p, unsigned char c) {
    if (c == '-') {
        if (p->comment_dashes < 2) p->comment_dashes++;
        return;
    }
    if (c == '>' && p->comment_dashes >= 2) {
        p->mode = MOS_WEB_HTML_MODE_TEXT;
        p->comment_dashes = 0;
        return;
    }
    p->comment_dashes = 0;
}

static void CDataByte(mos_web_html_parser_t* p, unsigned char c) {
    if (c == ']') {
        p->cdata_pending++;
        if (p->cdata_pending >= 3) {
            /* Only the last two ']' can begin the terminator. */
            if (!p->in_head) AppendTextByte(p, ']');
            p->cdata_pending = 2;
        }
        return;
    }
    if (c == '>' && p->cdata_pending >= 2) {
        p->cdata_pending = 0;
        p->mode = MOS_WEB_HTML_MODE_TEXT;
        return;
    }
    while (p->cdata_pending > 0) {
        if (!p->in_head) AppendTextByte(p, ']');
        p->cdata_pending--;
    }
    if (!p->in_head) AppendTextByte(p, c);
}

static bool IsTagStart(unsigned char c) {
    return AsciiAlpha(c) || c == '/' || c == '!' || c == '?';
}

static void AppendTagChar(mos_web_html_parser_t* p, char c) {
    if (p->tag_len + 1 >= sizeof(p->tag)) {
        p->tag_overflow = true;
        return;
    }
    p->tag[p->tag_len++] = c;
}

static void TagByte(mos_web_html_parser_t* p, unsigned char c) {
    if (!p->tag_started && p->tag_len == 0) {
        if (!IsTagStart(c)) {
            EmitLiteral(p, '<');
            p->mode = MOS_WEB_HTML_MODE_TEXT;
            TextProcess(p, c);
            return;
        }
        p->tag_started = true;
    }
    if (p->tag_overflow) {
        if (p->tag_quote) {
            if (c == (unsigned char)p->tag_quote) p->tag_quote = 0;
        } else if (c == '>') {
            p->tag_len = 0;
            p->tag_started = false;
            p->tag_quote = 0;
            p->mode = MOS_WEB_HTML_MODE_TEXT;
        }
        return;
    }
    if (p->tag_quote) {
        if (c == (unsigned char)p->tag_quote) p->tag_quote = 0;
        AppendTagChar(p, (char)c);
        return;
    }
    if (c == '>') {
        ProcessTag(p);
        p->tag_len = 0;
        p->tag_started = false;
        p->tag_quote = 0;
        /* ProcessTag may have entered raw-skip mode for script/style/form. */
        if (p->mode == MOS_WEB_HTML_MODE_TAG) p->mode = MOS_WEB_HTML_MODE_TEXT;
        return;
    }
    if (c == '"' || c == '\'') p->tag_quote = (char)c;
    AppendTagChar(p, (char)c);
    if (!p->tag_overflow) {
        if (p->tag_len == 3 && memcmp(p->tag, "!--", 3) == 0) {
            p->mode = MOS_WEB_HTML_MODE_COMMENT;
            p->comment_dashes = 0;
            p->tag_len = 0;
            p->tag_started = false;
            p->tag_quote = 0;
        } else if (p->tag_len == 8 && memcmp(p->tag, "![CDATA[", 8) == 0) {
            p->mode = MOS_WEB_HTML_MODE_CDATA;
            p->cdata_pending = 0;
            p->tag_len = 0;
            p->tag_started = false;
            p->tag_quote = 0;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Tag processing                                                            */

static void ProcessTag(mos_web_html_parser_t* p) {
    const char* t = p->tag;
    const size_t n = p->tag_len;
    if (n == 0) return;
    if (t[0] == '!' || t[0] == '?') return; /* doctype / declaration / PI */
    size_t i = 0;
    bool closing = false;
    if (t[i] == '/') {
        closing = true;
        ++i;
    }
    while (i < n && AsciiSpace((unsigned char)t[i])) ++i;
    const size_t ns = i;
    while (i < n &&
           (AsciiAlpha((unsigned char)t[i]) || (t[i] >= '0' && t[i] <= '9') ||
            t[i] == ':' || t[i] == '-' || t[i] == '_')) {
        ++i;
    }
    const size_t ne = i;
    char name[40];
    if (ne == ns) return;
    size_t name_len = 0;
    for (size_t k = ns; k < ne && name_len < sizeof(name) - 1; ++k) {
        name[name_len++] = (char)AsciiLower((unsigned char)t[k]);
    }
    name[name_len] = '\0';
    /* Strip an XML namespace prefix like the Reader parser does. */
    char* colon = strchr(name, ':');
    char* plain = name;
    if (colon != NULL) {
        plain = colon + 1;
        if (*plain == '\0') return;
    }
    const bool self_any = TagEndsWithSlash(t, n);
    const bool self_strict = TagSelfClosing(t, n);

    if (p->in_head) {
        if (strcmp(plain, "head") == 0) {
            if (closing) p->in_head = false;
            return;
        }
        if (!closing && strcmp(plain, "body") == 0) {
            p->in_head = false;
            return;
        }
        if (!closing && IsSkipTag(plain)) {
            if (!self_any) StartSkip(p, plain);
            return;
        }
        if (!closing && !IsHeadAllowedTag(plain)) {
            p->in_head = false; /* malformed <head>; fall through to content */
        } else {
            return;
        }
    }

    if (closing) {
        if (strcmp(plain, "head") == 0) {
            p->in_head = false;
            return;
        }
        if (strcmp(plain, "a") == 0) {
            CloseLink(p);
            return;
        }
        if (strcmp(plain, "pre") == 0) {
            EndBlock(p);
            if (p->pre_depth > 0) p->pre_depth--;
            return;
        }
        if (strcmp(plain, "blockquote") == 0) {
            EndBlock(p);
            if (p->quote_depth > 0) p->quote_depth--;
            return;
        }
        if (strcmp(plain, "ul") == 0 || strcmp(plain, "ol") == 0) {
            EndBlock(p);
            if (p->list_depth > 0) p->list_depth--;
            return;
        }
        if (strcmp(plain, "li") == 0) {
            EndBlock(p);
            if (p->li_depth > 0) p->li_depth--;
            return;
        }
        uint8_t level = 0;
        if (IsHeadingName(plain, &level)) {
            EndBlock(p);
            if (p->heading_level == level) p->heading_level = 0;
            return;
        }
        if (IsBlockBreakTag(plain)) EndBlock(p);
        return;
    }

    if (IsSkipTag(plain)) {
        if (!self_any) StartSkip(p, plain);
        return;
    }
    if (strcmp(plain, "head") == 0) {
        if (!self_any) p->in_head = true;
        return;
    }
    if (strcmp(plain, "a") == 0) {
        if (self_strict) {
            if (p->link_open) CloseLink(p);
        } else {
            OpenLink(p, t, n);
        }
        return;
    }
    if (strcmp(plain, "img") == 0 || strcmp(plain, "image") == 0) {
        EmitAlternateText(p, t, n);
        return;
    }
    if (strcmp(plain, "br") == 0) {
        AppendLineBreak(p);
        return;
    }
    if (strcmp(plain, "pre") == 0) {
        EndBlock(p);
        if (p->pre_depth < 16) p->pre_depth++;
        return;
    }
    if (strcmp(plain, "blockquote") == 0) {
        EndBlock(p);
        if (p->quote_depth < 16) p->quote_depth++;
        return;
    }
    if (strcmp(plain, "ul") == 0 || strcmp(plain, "ol") == 0) {
        EndBlock(p);
        if (p->list_depth < 8) {
            p->list_ordered[p->list_depth] = (plain[0] == 'o');
            p->list_depth++;
        }
        return;
    }
    if (strcmp(plain, "li") == 0) {
        EndBlock(p);
        if (p->li_depth < 16) p->li_depth++;
        return;
    }
    uint8_t level = 0;
    if (IsHeadingName(plain, &level)) {
        EndBlock(p);
        p->heading_level = level;
        return;
    }
    if (strcmp(plain, "hr") == 0) {
        EndBlock(p);
        return;
    }
    if (IsBlockBreakTag(plain)) EndBlock(p);
}

static void TextProcess(mos_web_html_parser_t* p, unsigned char c) {
    if (p->in_head && c != '<') return;
    for (;;) {
        if (p->entity_len > 0) {
            if (c == ';') {
                p->entity[p->entity_len++] = ';';
                p->entity[p->entity_len] = '\0';
                char decoded[64];
                bool ov = false;
                const size_t n =
                    DecodeEntities(p->entity, p->entity_len, decoded, sizeof(decoded), &ov);
                for (size_t i = 0; i < n && !p->halted; ++i) {
                    AppendTextByte(p, (unsigned char)decoded[i]);
                }
                p->entity_len = 0;
                return;
            }
            if (c == '<' || c == '&' || AsciiSpace(c) || p->entity_len >= 16) {
                /* Unterminated entity: emit the literal bytes collected so far. */
                for (uint8_t i = 0; i < p->entity_len && !p->halted; ++i) {
                    AppendTextByte(p, (unsigned char)p->entity[i]);
                }
                p->entity_len = 0;
                /* fall through and process c normally */
            } else {
                p->entity[p->entity_len++] = (char)c;
                return;
            }
        }
        if (c == '<') {
            p->tag_len = 0;
            p->tag_started = false;
            p->tag_overflow = false;
            p->tag_quote = 0;
            p->mode = MOS_WEB_HTML_MODE_TAG;
            return;
        }
        if (c == '&') {
            p->entity[0] = '&';
            p->entity_len = 1;
            return;
        }
        AppendTextByte(p, c);
        return;
    }
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */

void mos_web_html_document_init(mos_web_html_document_t* doc, char* text, uint32_t text_cap,
                                mos_web_html_block_t* blocks, uint32_t block_cap,
                                mos_web_html_link_t* links, uint32_t link_cap,
                                mos_web_html_span_t* spans, uint32_t span_cap) {
    if (doc == NULL) return;
    memset(doc, 0, sizeof(*doc));
    doc->text = text;
    doc->text_cap = text != NULL ? (text_cap > MOS_WEB_HTML_TEXT_MAX ? MOS_WEB_HTML_TEXT_MAX : text_cap) : 0;
    doc->blocks = blocks;
    doc->block_cap = blocks != NULL
                         ? (block_cap > MOS_WEB_HTML_BLOCKS_MAX ? MOS_WEB_HTML_BLOCKS_MAX : block_cap)
                         : 0;
    doc->links = links;
    doc->link_cap = links != NULL
                        ? (link_cap > MOS_WEB_HTML_LINKS_MAX ? MOS_WEB_HTML_LINKS_MAX : link_cap)
                        : 0;
    doc->spans = spans;
    doc->span_cap = spans != NULL
                        ? (span_cap > MOS_WEB_HTML_SPANS_MAX ? MOS_WEB_HTML_SPANS_MAX : span_cap)
                        : 0;
}

bool mos_web_html_parser_init(mos_web_html_parser_t* parser, mos_web_html_document_t* doc,
                              const mos_web_html_options_t* options) {
    if (parser == NULL || doc == NULL) return false;
    memset(parser, 0, sizeof(*parser));
    parser->doc = doc;
    parser->mode = MOS_WEB_HTML_MODE_TEXT;
    parser->last_space = true;
    if (options != NULL) {
        parser->resolve_link = options->resolve_link;
        parser->resolver_ctx = options->resolver_ctx;
        if (options->base_url != NULL) {
            const size_t n = strlen(options->base_url);
            if (n > 0 && n < sizeof(parser->base_url)) {
                memcpy(parser->base_url, options->base_url, n + 1);
                parser->base_valid = true;
            }
        }
    }
    return true;
}

void mos_web_html_parser_feed(mos_web_html_parser_t* parser, const void* data, size_t size) {
    if (parser == NULL || parser->doc == NULL || parser->finished || parser->halted ||
        parser->input_full || data == NULL || size == 0) {
        return;
    }
    if (parser->input_bytes >= MOS_WEB_HTML_INPUT_MAX) {
        parser->doc->flags |= MOS_WEB_HTML_DOC_TRUNCATED_INPUT;
        parser->input_full = true;
        return;
    }
    size_t usable = size;
    const size_t room = (size_t)MOS_WEB_HTML_INPUT_MAX - parser->input_bytes;
    if (usable > room) {
        usable = room;
        parser->doc->flags |= MOS_WEB_HTML_DOC_TRUNCATED_INPUT;
        parser->input_full = true;
    }
    const uint8_t* bytes = (const uint8_t*)data;
    for (size_t i = 0; i < usable; ++i) {
        parser->input_bytes++;
        const unsigned char c = bytes[i];
        switch (parser->mode) {
            case MOS_WEB_HTML_MODE_TEXT:
                if (parser->in_head) {
                    if (c == '<') {
                        TextProcess(parser, c);
                    } else if (!AsciiSpace(c)) {
                        /* Malformed <head> without </head>: non-space text
                         * implicitly starts body content. */
                        parser->in_head = false;
                        TextProcess(parser, c);
                    }
                } else {
                    TextProcess(parser, c);
                }
                break;
            case MOS_WEB_HTML_MODE_TAG:
                TagByte(parser, c);
                break;
            case MOS_WEB_HTML_MODE_COMMENT:
                CommentByte(parser, c);
                break;
            case MOS_WEB_HTML_MODE_CDATA:
                CDataByte(parser, c);
                break;
            case MOS_WEB_HTML_MODE_SKIP:
                SkipByte(parser, c);
                break;
            default:
                parser->mode = MOS_WEB_HTML_MODE_TEXT;
                break;
        }
        if (parser->halted) break;
    }
}

void mos_web_html_parser_finish(mos_web_html_parser_t* parser) {
    if (parser == NULL || parser->doc == NULL || parser->finished) return;
    parser->finished = true;
    if (parser->halted) {
        EndBlock(parser);
        return;
    }
    if (parser->mode == MOS_WEB_HTML_MODE_TEXT) {
        if (parser->entity_len > 0) {
            for (uint8_t i = 0; i < parser->entity_len; ++i) {
                EmitLiteral(parser, (unsigned char)parser->entity[i]);
            }
            parser->entity_len = 0;
        }
    } else if (parser->mode == MOS_WEB_HTML_MODE_TAG) {
        if (!parser->tag_started) EmitLiteral(parser, '<');
    } else if (parser->mode == MOS_WEB_HTML_MODE_CDATA) {
        while (parser->cdata_pending > 0) {
            if (!parser->in_head) AppendTextByte(parser, ']');
            parser->cdata_pending--;
        }
    }
    EndBlock(parser);
    parser->link_open = false;
    parser->link_recorded = false;
}

int mos_web_html_link_at(const mos_web_html_document_t* doc, uint32_t block,
                         uint32_t byte_offset) {
    if (doc == NULL || doc->spans == NULL) return -1;
    const uint32_t count =
        doc->span_count > doc->span_cap ? doc->span_cap : doc->span_count;
    for (uint32_t i = 0; i < count; ++i) {
        const mos_web_html_span_t* s = &doc->spans[i];
        if (s->block != block) continue;
        if (byte_offset >= s->text_offset &&
            byte_offset < s->text_offset + s->text_length) {
            if (s->link < doc->link_count) return (int)s->link;
        }
    }
    return -1;
}
