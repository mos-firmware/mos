/* Pure C selection/word/quote/seek helpers for native mReader (P2-04a). */
#include <string.h>

#include "mos_reader_selection.h"

enum {
    CP_OTHER = 0,
    CP_WORD = 1,
    CP_APOSTROPHE = 2,
    CP_HYPHEN = 3,
};

static bool decode_utf8(const unsigned char* s, size_t len, uint32_t* cp, size_t* used) {
    if (!s || len == 0) return false;
    const unsigned char b0 = s[0];
    if (b0 < 0x80u) {
        *cp = b0;
        *used = 1;
        return true;
    }
    size_t n = 0;
    uint32_t value = 0;
    uint32_t minimum = 0;
    if ((b0 & 0xE0u) == 0xC0u) {
        n = 2;
        value = b0 & 0x1Fu;
        minimum = 0x80u;
    } else if ((b0 & 0xF0u) == 0xE0u) {
        n = 3;
        value = b0 & 0x0Fu;
        minimum = 0x800u;
    } else if ((b0 & 0xF8u) == 0xF0u) {
        n = 4;
        value = b0 & 0x07u;
        minimum = 0x10000u;
    } else {
        *cp = 0xFFFDu;
        *used = 1;
        return false;
    }
    if (len < n) {
        *cp = 0xFFFDu;
        *used = 1;
        return false;
    }
    for (size_t i = 1; i < n; ++i) {
        if ((s[i] & 0xC0u) != 0x80u) {
            *cp = 0xFFFDu;
            *used = 1;
            return false;
        }
        value = (value << 6) | (s[i] & 0x3Fu);
    }
    if (value < minimum || value > 0x10FFFFu || (value >= 0xD800u && value <= 0xDFFFu)) {
        *cp = 0xFFFDu;
        *used = 1;
        return false;
    }
    *cp = value;
    *used = n;
    return true;
}

static bool is_unicode_space(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f' || cp == '\v' ||
           cp == 0x00A0u || cp == 0x1680u || (cp >= 0x2000u && cp <= 0x200Au) ||
           cp == 0x2028u || cp == 0x2029u || cp == 0x202Fu || cp == 0x205Fu ||
           cp == 0x3000u;
}

static bool is_unicode_punctuation(uint32_t cp) {
    if (cp < 0x80u) return false;
    if (cp == 0x00ABu || cp == 0x00BBu || cp == 0x00B7u) return true;
    if (cp == 0x2010u || cp == 0x2011u || cp == 0x2012u || cp == 0x2013u || cp == 0x2014u ||
        cp == 0x2015u || cp == 0x2018u || cp == 0x2019u || cp == 0x201Au || cp == 0x201Bu ||
        cp == 0x201Cu || cp == 0x201Du || cp == 0x201Eu || cp == 0x2026u || cp == 0x2039u ||
        cp == 0x203Au || cp == 0x2044u) {
        return true;
    }
    if (cp >= 0x2000u && cp <= 0x206Fu) return true;
    if (cp >= 0x2E00u && cp <= 0x2E7Fu) return true;
    if (cp >= 0x3000u && cp <= 0x303Fu) return true;
    if (cp >= 0xFE10u && cp <= 0xFE1Fu) return true;
    if (cp >= 0xFE30u && cp <= 0xFE4Fu) return true;
    if (cp >= 0xFF00u && cp <= 0xFF0Fu) return true;
    if (cp >= 0xFF1Au && cp <= 0xFF20u) return true;
    if (cp >= 0xFF3Bu && cp <= 0xFF40u) return true;
    if (cp >= 0xFF5Bu && cp <= 0xFF65u) return true;
    return false;
}

static int classify_cp(uint32_t cp, bool decoded) {
    if (!decoded) return CP_OTHER;
    if (cp == '\'' || cp == 0x2019u) return CP_APOSTROPHE;
    if (cp == '-' || cp == 0x2010u || cp == 0x2011u) return CP_HYPHEN;
    if (is_unicode_space(cp) || is_unicode_punctuation(cp)) return CP_OTHER;
    if (cp < 0x80u) {
        if ((cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
            return CP_WORD;
        }
        if (cp == '_') return CP_WORD;
        return CP_OTHER;
    }
    return CP_WORD;
}

/* Decode one char at pos. */
static bool char_at(const char* line, size_t len, size_t pos, uint32_t* cp,
                    size_t* next, int* cls) {
    if (!line || pos >= len) return false;
    bool ok = decode_utf8((const unsigned char*)line + pos, len - pos, cp, next);
    if (*next == 0 || pos + *next > len) {
        *next = 1;
        *cp = 0xFFFDu;
        ok = false;
    }
    *cls = classify_cp(*cp, ok);
    return ok;
}

static bool prev_char(const char* line, size_t len, size_t pos, uint32_t* cp,
                      size_t* prev_start, int* cls) {
    if (!line || pos == 0 || pos > len) return false;
    size_t start = pos - 1;
    while (start > 0 && (((unsigned char)line[start] & 0xC0u) == 0x80u)) --start;
    uint32_t c = 0;
    size_t used = 0;
    bool ok = decode_utf8((const unsigned char*)line + start, len - start, &c, &used);
    if (!ok || start + used != pos) {
        /* Fall back one byte so malformed input still yields a boundary. */
        if (used != pos - start) {
            start = pos - 1;
            c = (unsigned char)line[start];
            ok = false;
        }
    }
    *cp = c;
    *prev_start = start;
    *cls = classify_cp(c, ok);
    return true;
}

static bool is_trailing_hyphen_byte(const char* line, size_t len, size_t pos,
                                    bool hyphenated_line, uint32_t cp) {
    (void)line;
    return hyphenated_line && cp == '-' && pos + 1 == len;
}

bool mos_reader_selection_word_span(const char* line, size_t line_len,
                                    bool hyphenated_line, size_t byte_offset,
                                    size_t* start_out, size_t* end_out) {
    if (start_out) *start_out = 0;
    if (end_out) *end_out = 0;
    if (!line || line_len == 0 || !start_out || !end_out || byte_offset >= line_len) {
        return false;
    }
    /* Locate the codepoint containing byte_offset. */
    size_t pos = 0;
    size_t target_start = 0, target_next = 0;
    uint32_t target_cp = 0;
    int target_cls = CP_OTHER;
    bool found = false;
    while (pos < line_len) {
        size_t next = 0;
        uint32_t cp = 0;
        int cls = CP_OTHER;
        char_at(line, line_len, pos, &cp, &next, &cls);
        if (byte_offset >= pos && byte_offset < pos + next) {
            target_start = pos;
            target_next = pos + next;
            target_cp = cp;
            target_cls = cls;
            found = true;
            break;
        }
        pos += next;
    }
    if (!found) return false;

    /* Tapping the layout-added trailing hyphen selects the word before it. */
    if (is_trailing_hyphen_byte(line, line_len, target_start, hyphenated_line, target_cp)) {
        if (target_start == 0) return false;
        uint32_t pcp = 0;
        size_t pstart = 0;
        int pcls = CP_OTHER;
        if (!prev_char(line, line_len, target_start, &pcp, &pstart, &pcls) || pcls != CP_WORD) {
            return false;
        }
        /* target_next becomes the end of that previous word character. */
        const size_t hyphen_start = target_start;
        target_start = pstart;
        target_next = hyphen_start;
        target_cp = pcp;
        target_cls = pcls;
    }

    if (target_cls == CP_WORD) {
        /* okay */
    } else if (target_cls == CP_APOSTROPHE || target_cls == CP_HYPHEN) {
        uint32_t pre = 0, nxt = 0;
        size_t pstart = 0, nnext = 0;
        int pcls = CP_OTHER, ncls = CP_OTHER;
        bool has_prev = prev_char(line, line_len, target_start, &pre, &pstart, &pcls);
        bool has_next = target_start + (target_next - target_start) < line_len &&
                        char_at(line, line_len, target_next, &nxt, &nnext, &ncls);
        if (!has_prev || !has_next || pcls != CP_WORD || ncls != CP_WORD) return false;
    } else {
        return false;
    }

    size_t start = target_start;
    size_t end = target_next;

    /* Expand left across word chars and interior connectors. */
    while (start > 0) {
        uint32_t pcp = 0;
        size_t pstart = 0;
        int pcls = CP_OTHER;
        if (!prev_char(line, line_len, start, &pcp, &pstart, &pcls)) break;
        if (pcls == CP_WORD) {
            start = pstart;
            continue;
        }
        if (pcls == CP_APOSTROPHE || pcls == CP_HYPHEN) {
            uint32_t pp = 0;
            size_t ppstart = 0;
            int ppcls = CP_OTHER;
            if (pstart > 0 && prev_char(line, line_len, pstart, &pp, &ppstart, &ppcls) &&
                ppcls == CP_WORD) {
                start = ppstart;
                continue;
            }
        }
        break;
    }

    /* Expand right across word chars and interior connectors; never include
     * the layout-added trailing hyphen. */
    while (end < line_len) {
        uint32_t ncp = 0;
        size_t nnext = 0;
        int ncls = CP_OTHER;
        char_at(line, line_len, end, &ncp, &nnext, &ncls);
        if (is_trailing_hyphen_byte(line, line_len, end, hyphenated_line, ncp)) break;
        if (ncls == CP_WORD) {
            end += nnext;
            continue;
        }
        if (ncls == CP_APOSTROPHE || ncls == CP_HYPHEN) {
            uint32_t nn = 0;
            size_t nnnext = 0;
            int nncls = CP_OTHER;
            if (end + nnext < line_len &&
                char_at(line, line_len, end + nnext, &nn, &nnnext, &nncls) && nncls == CP_WORD) {
                end += nnext;
                continue;
            }
        }
        break;
    }

    /* If the anchor was a trailing hyphen mapped to previous word, ensure a
     * final trailing hyphen was not accidentally included by the right loop. */
    if (hyphenated_line && end > start && line[end - 1] == '-' && end == line_len) {
        /* Should already have stopped above; guard anyway. */
        --end;
    }
    if (end <= start) return false;
    *start_out = start;
    *end_out = end;
    return true;
}

static int glyph_class(const mos_reader_selection_glyph_t* glyph) {
    if (!glyph) return CP_OTHER;
    /* Missing glyphs still represent rendered placeholder cells; they are not
     * selectable word letters. */
    if (glyph->missing) return CP_OTHER;
    return classify_cp(glyph->codepoint, true);
}

bool mos_reader_selection_from_glyphs(const mos_reader_selection_glyph_t* glyphs,
                                      size_t count, const char* line,
                                      size_t line_len, bool hyphenated_line,
                                      int32_t x, int32_t y,
                                      mos_reader_selection_t* out) {
    if (!glyphs || count == 0 || !out || !line || line_len == 0 || count > MOS_READER_SELECTION_MAX_GLYPHS) {
        return false;
    }
    size_t hit = count;
    for (size_t i = 0; i < count; ++i) {
        const mos_reader_selection_glyph_t* g = &glyphs[i];
        if (g->w <= 0 || g->h <= 0) continue;
        if (x >= g->x && x < g->x + g->w && y >= g->y && y < g->y + g->h) {
            hit = i;
            break;
        }
    }
    if (hit == count) return false;

    const size_t last = count - 1;
    if (hyphenated_line && glyphs[last].codepoint == '-' && hit == last) {
        if (last == 0) return false;
        hit = last - 1;
    }
    int cls = glyph_class(&glyphs[hit]);
    if (cls == CP_WORD) {
        /* ok */
    } else if (cls == CP_APOSTROPHE || cls == CP_HYPHEN) {
        if (hit == 0 || hit + 1 >= count) return false;
        if (glyph_class(&glyphs[hit - 1]) != CP_WORD ||
            glyph_class(&glyphs[hit + 1]) != CP_WORD) {
            return false;
        }
    } else {
        return false;
    }

    size_t start = hit;
    size_t end = hit + 1;

    while (start > 0) {
        int pc = glyph_class(&glyphs[start - 1]);
        if (pc == CP_WORD) {
            --start;
            continue;
        }
        if ((pc == CP_APOSTROPHE || pc == CP_HYPHEN) && start >= 2 &&
            glyph_class(&glyphs[start - 2]) == CP_WORD) {
            start -= 2;
            continue;
        }
        break;
    }
    while (end < count) {
        if (hyphenated_line && end == last && glyphs[end].codepoint == '-') break;
        int nc = glyph_class(&glyphs[end]);
        if (nc == CP_WORD) {
            ++end;
            continue;
        }
        if ((nc == CP_APOSTROPHE || nc == CP_HYPHEN) && end + 1 < count &&
            glyph_class(&glyphs[end + 1]) == CP_WORD) {
            ++end;
            continue;
        }
        break;
    }
    if (end <= start) return false;
    /* Exclude any layout-added trailing hyphen defensively. */
    if (hyphenated_line && end == count && glyphs[end - 1].codepoint == '-') {
        if (end - 1 <= start) return false;
        --end;
    }
    uint32_t b0 = glyphs[start].byte_start;
    uint32_t b1 = glyphs[end - 1].byte_end;
    if (b0 >= b1 || b1 > line_len) return false;

    mos_reader_selection_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    size_t span = b1 - b0;
    size_t copy = span;
    if (copy > MOS_READER_SELECTION_WORD_MAX) {
        copy = MOS_READER_SELECTION_WORD_MAX;
        /* Do not split a UTF-8 sequence. */
        while (copy > 0 && (((unsigned char)line[b0 + copy]) & 0xC0u) == 0x80u) --copy;
        tmp.truncated = true;
    }
    if (copy > 0) memcpy(tmp.word, line + b0, copy);
    tmp.word[copy] = '\0';

    int32_t min_x = glyphs[start].x;
    int32_t min_y = glyphs[start].y;
    int32_t max_x = glyphs[start].x + glyphs[start].w;
    int32_t max_y = glyphs[start].y + glyphs[start].h;
    for (size_t i = start + 1; i < end; ++i) {
        if (glyphs[i].x < min_x) min_x = glyphs[i].x;
        if (glyphs[i].y < min_y) min_y = glyphs[i].y;
        if (glyphs[i].x + glyphs[i].w > max_x) max_x = glyphs[i].x + glyphs[i].w;
        if (glyphs[i].y + glyphs[i].h > max_y) max_y = glyphs[i].y + glyphs[i].h;
    }
    if (max_x <= min_x || max_y <= min_y) return false;
    tmp.rects[0].x = min_x;
    tmp.rects[0].y = min_y;
    tmp.rects[0].w = max_x - min_x;
    tmp.rects[0].h = max_y - min_y;
    tmp.rect_count = 1;
    tmp.chapter_index = -1;
    tmp.page = -1;
    *out = tmp;
    return true;
}

static size_t item_visible_len(const mos_reader_selection_item_t* item) {
    if (!item || !item->text) return 0;
    size_t len = item->len;
    if (item->hyphenated && len > 0 && item->text[len - 1] == '-') --len;
    return len;
}

static bool item_can_join(const mos_reader_selection_item_t* item) {
    return item && item->text_kind && item->text && item->len > 0 &&
           !item->chapter_title && !item->centered;
}

static bool fragments_linked(const mos_reader_selection_item_t* prev,
                             const mos_reader_selection_item_t* next) {
    if (!prev || !next || !item_can_join(prev) || !item_can_join(next)) return false;
    if (!prev->hyphenated) return false;
    if (prev->source_block != UINT32_MAX && next->source_block != UINT32_MAX) {
        return prev->source_chapter == next->source_chapter &&
               prev->source_block == next->source_block &&
               prev->source_end == next->source_begin;
    }
    if (prev->source_block == UINT32_MAX && next->source_block == UINT32_MAX) {
        /* Live-preview TXT items have no block/source anchors; an immediate
         * non-indented/non-paragraph continuation after a layout hyphen is the
         * same wrapped word. */
        return !next->para_indent && !next->para_gap_before;
    }
    return false;
}

bool mos_reader_selection_join_chain(const mos_reader_selection_item_t* items,
                                     size_t count, size_t item_index,
                                     size_t word_start, size_t word_end,
                                     mos_reader_selection_chain_t* out) {
    if (!items || !out || item_index >= count || word_start >= word_end) return false;
    const mos_reader_selection_item_t* selected = &items[item_index];
    if (!item_can_join(selected) || word_end > selected->len) return false;
    memset(out, 0, sizeof(*out));
    out->fragments[0].item_index = item_index;
    out->fragments[0].span_start = word_start;
    out->fragments[0].span_end = word_end;
    out->fragment_count = 1;

    /* Left: only a word starting at line byte 0 can be a hyphenation
     * continuation from the previous rendered item. */
    while (out->fragment_count > 0 && out->fragments[0].span_start == 0) {
        const size_t idx = out->fragments[0].item_index;
        const mos_reader_selection_item_t* cur = &items[idx];
        if (idx == 0) {
            /* Page-leading line-start word without paragraph start may be a
             * suffix from the previous page; current page cannot prove it. */
            if (!cur->para_indent && !cur->para_gap_before &&
                (cur->source_block == UINT32_MAX || cur->source_begin > 0)) {
                out->incomplete = true;
            }
            break;
        }
        const mos_reader_selection_item_t* prev = &items[idx - 1];
        if (!item_can_join(prev) || !prev->hyphenated) break;
        if (prev->source_block != UINT32_MAX && cur->source_block != UINT32_MAX) {
            if (prev->source_chapter != cur->source_chapter ||
                prev->source_block != cur->source_block ||
                prev->source_end != cur->source_begin) {
                break; /* unrelated leading word / new paragraph */
            }
        } else if (!(prev->source_block == UINT32_MAX && cur->source_block == UINT32_MAX)) {
            break;
        } else if (cur->para_indent || cur->para_gap_before) {
            break;
        }
        const size_t pvis = item_visible_len(prev);
        if (pvis == 0) {
            out->incomplete = true;
            break;
        }
        size_t ps = 0, pe = 0;
        if (!mos_reader_selection_word_span(prev->text, prev->len, prev->hyphenated,
                                            pvis - 1, &ps, &pe) ||
            pe != pvis) {
            out->incomplete = true;
            break;
        }
        if (out->fragment_count >= MOS_READER_SELECTION_MAX_FRAGMENTS) {
            out->incomplete = true;
            break;
        }
        for (size_t i = out->fragment_count; i > 0; --i) {
            out->fragments[i] = out->fragments[i - 1];
        }
        out->fragments[0].item_index = idx - 1;
        out->fragments[0].span_start = ps;
        out->fragments[0].span_end = pe;
        ++out->fragment_count;
    }

    /* Right: a word ending at the visible end of a hyphenated line must have
     * its continuation on the same page, or it is explicitly incomplete. */
    while (out->fragment_count > 0) {
        const size_t last = out->fragment_count - 1;
        const size_t idx = out->fragments[last].item_index;
        const size_t wend = out->fragments[last].span_end;
        const mos_reader_selection_item_t* cur = &items[idx];
        if (!cur->hyphenated || wend != item_visible_len(cur)) break;
        if (idx + 1 >= count) {
            out->incomplete = true;
            break;
        }
        const mos_reader_selection_item_t* next = &items[idx + 1];
        if (!item_can_join(next) || next->para_indent || next->para_gap_before ||
            !fragments_linked(cur, next)) {
            out->incomplete = true;
            break;
        }
        size_t ns = 0, ne = 0;
        if (!mos_reader_selection_word_span(next->text, next->len, next->hyphenated,
                                            0, &ns, &ne) ||
            ns != 0) {
            out->incomplete = true;
            break;
        }
        if (out->fragment_count >= MOS_READER_SELECTION_MAX_FRAGMENTS) {
            out->incomplete = true;
            break;
        }
        out->fragments[out->fragment_count].item_index = idx + 1;
        out->fragments[out->fragment_count].span_start = ns;
        out->fragments[out->fragment_count].span_end = ne;
        ++out->fragment_count;
    }

    /* Join exact word bytes in fragment order (layout hyphens are outside the
     * spans). Byte cap is UTF-8 boundary safe and marks truncated. */
    size_t used = 0;
    for (size_t f = 0; f < out->fragment_count; ++f) {
        const mos_reader_selection_fragment_t* frag = &out->fragments[f];
        const mos_reader_selection_item_t* item = &items[frag->item_index];
        if (!item->text || frag->span_end > item->len || frag->span_start >= frag->span_end) {
            out->incomplete = true;
            continue;
        }
        size_t start = frag->span_start;
        size_t copy = frag->span_end - frag->span_start;
        if (used + copy > MOS_READER_SELECTION_WORD_MAX) {
            size_t take = MOS_READER_SELECTION_WORD_MAX - used;
            while (take > 0 && start + take < item->len &&
                   (((unsigned char)item->text[start + take]) & 0xC0u) == 0x80u) {
                --take;
            }
            if (take > 0) {
                memcpy(out->word + used, item->text + start, take);
                used += take;
            }
            out->truncated = true;
            break;
        }
        memcpy(out->word + used, item->text + start, copy);
        used += copy;
    }
    out->word[used] = '\0';
    return used > 0 || out->incomplete || out->truncated;
}

static bool copy_cp_utf8(uint32_t cp, char* dst, size_t cap, size_t* used) {
    unsigned char bytes[4];
    size_t n = 0;
    if (cp < 0x80u) {
        bytes[n++] = (unsigned char)cp;
    } else if (cp < 0x800u) {
        bytes[n++] = (unsigned char)(0xC0u | (cp >> 6));
        bytes[n++] = (unsigned char)(0x80u | (cp & 0x3Fu));
    } else if (cp < 0x10000u) {
        bytes[n++] = (unsigned char)(0xE0u | (cp >> 12));
        bytes[n++] = (unsigned char)(0x80u | ((cp >> 6) & 0x3Fu));
        bytes[n++] = (unsigned char)(0x80u | (cp & 0x3Fu));
    } else {
        bytes[n++] = (unsigned char)(0xF0u | (cp >> 18));
        bytes[n++] = (unsigned char)(0x80u | ((cp >> 12) & 0x3Fu));
        bytes[n++] = (unsigned char)(0x80u | ((cp >> 6) & 0x3Fu));
        bytes[n++] = (unsigned char)(0x80u | (cp & 0x3Fu));
    }
    if (!dst || !used) return true;
    if (*used + n + 1 > cap) return false;
    memcpy(dst + *used, bytes, n);
    *used += n;
    dst[*used] = '\0';
    return true;
}

bool mos_reader_selection_append_normalized(char* dst, size_t* used, size_t cap,
                                            const char* text, bool hyphenated,
                                            bool separate) {
    if (!dst || !used || cap == 0 || *used >= cap) return false;
    dst[*used] = '\0';
    if (!text || !text[0]) return true;
    size_t len = strlen(text);
    if (hyphenated && len > 0 && text[len - 1] == '-') --len;
    /* Decode once to find trimmed bounds/non-space presence. */
    size_t first = 0, last = 0;
    bool any_nonspace = false;
    {
        size_t pos = 0;
        while (pos < len) {
            uint32_t cp = 0;
            size_t n = 0;
            decode_utf8((const unsigned char*)text + pos, len - pos, &cp, &n);
            if (n == 0 || pos + n > len) { n = 1; cp = (unsigned char)text[pos]; }
            if (!is_unicode_space(cp)) {
                if (!any_nonspace) {
                    first = pos;
                    any_nonspace = true;
                }
                last = pos + n;
            }
            pos += n;
        }
    }
    if (!any_nonspace) return true;
    if (separate && *used > 0 && dst[*used - 1] != ' ') {
        if (*used + 2 > cap) return false;
        dst[(*used)++] = ' ';
        dst[*used] = '\0';
    }
    bool prev_space = (*used == 0) || dst[*used - 1] == ' ';
    size_t pos = first;
    while (pos < last) {
        uint32_t cp = 0;
        size_t n = 0;
        decode_utf8((const unsigned char*)text + pos, last - pos, &cp, &n);
        if (n == 0 || pos + n > last) {
            cp = (unsigned char)text[pos];
            n = 1;
        }
        pos += n;
        if (is_unicode_space(cp)) {
            if (!prev_space) {
                if (!copy_cp_utf8(' ', dst, cap, used)) return false;
                prev_space = true;
            }
        } else {
            if (!copy_cp_utf8(cp, dst, cap, used)) return false;
            prev_space = false;
        }
    }
    return true;
}

bool mos_reader_selection_normalize_quote(const char* quote, char* dst, size_t cap) {
    if (!quote || !dst || cap == 0) return false;
    size_t used = 0;
    dst[0] = '\0';
    return mos_reader_selection_append_normalized(dst, &used, cap, quote, false, false);
}

int mos_reader_selection_count_matches(const char* haystack, const char* needle) {
    if (!haystack || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    int count = 0;
    const char* p = haystack;
    while ((p = strstr(p, needle)) != NULL) {
        ++count;
        if (count >= 2) return 2;
        p += 1;
        (void)nlen;
    }
    return count;
}

bool mos_reader_selection_quote_valid(const char* quote) {
    if (!quote || !quote[0]) return true;
    size_t len = strlen(quote);
    if (len > MOS_READER_SEEK_QUOTE_MAX) return false;
    size_t pos = 0;
    while (pos < len) {
        uint32_t cp = 0;
        size_t n = 0;
        if (!decode_utf8((const unsigned char*)quote + pos, len - pos, &cp, &n) ||
            n == 0 || pos + n > len) {
            return false;
        }
        pos += n;
    }
    return true;
}

mos_reader_seek_status_t mos_reader_selection_validate_chapter(int32_t chapter_index,
                                                                int32_t chapter_count) {
    if (chapter_index < -1) return MOS_READER_SEEK_INVALID_ARGUMENT;
    if (chapter_count <= 0) return MOS_READER_SEEK_OUT_OF_RANGE;
    if (chapter_index == -1) return MOS_READER_SEEK_OK;
    if (chapter_index >= chapter_count) return MOS_READER_SEEK_OUT_OF_RANGE;
    return MOS_READER_SEEK_OK;
}
