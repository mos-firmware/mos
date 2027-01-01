// SPDX-License-Identifier: MIT
#include "eBrowser/html_parser.h"
#include "eBrowser/compat.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>

static const char *s_void_elements[] = {
    "area", "base", "br", "col", "embed", "hr", "img", "input",
    "link", "meta", "param", "source", "track", "wbr", NULL
};

static const char *s_raw_text_elements[] = {
    "script", "style", "textarea", NULL
};

bool eb_html_is_void_element(const char *tag) {
    if (!tag) return false;
    for (int i = 0; s_void_elements[i]; i++) {
        if (strcasecmp(tag, s_void_elements[i]) == 0) return true;
    }
    return false;
}

static bool is_raw_text_element(const char *tag) {
    if (!tag) return false;
    for (int i = 0; s_raw_text_elements[i]; i++) {
        if (strcasecmp(tag, s_raw_text_elements[i]) == 0) return true;
    }
    return false;
}

void eb_tokenizer_init(eb_tokenizer_t *tok, const char *html, size_t len) {
    if (!tok) return;
    tok->input = html;
    tok->pos = 0;
    tok->len = len;
}

static void skip_whitespace(eb_tokenizer_t *tok) {
    while (tok->pos < tok->len && isspace((unsigned char)tok->input[tok->pos]))
        tok->pos++;
}

static char peek(eb_tokenizer_t *tok) {
    return (tok->pos < tok->len) ? tok->input[tok->pos] : '\0';
}

static char advance(eb_tokenizer_t *tok) {
    return (tok->pos < tok->len) ? tok->input[tok->pos++] : '\0';
}

static bool starts_with(eb_tokenizer_t *tok, const char *str) {
    size_t slen = strlen(str);
    if (tok->pos + slen > tok->len) return false;
    return strncasecmp(tok->input + tok->pos, str, slen) == 0;
}

/* A '<' starts markup only when a letter, '/', '!' or '?' follows it (the HTML
 * "tag open state"); otherwise, as in "a < b" or "x <= 5", it is text. */
static bool tag_opens_at(eb_tokenizer_t *tok, size_t pos) {
    if (pos + 1 >= tok->len || tok->input[pos] != '<') return false;
    char c = tok->input[pos + 1];
    return isalpha((unsigned char)c) || c == '/' || c == '!' || c == '?';
}

static void parse_tag_name(eb_tokenizer_t *tok, char *out, size_t max) {
    size_t i = 0;
    while (tok->pos < tok->len && i < max - 1) {
        char c = peek(tok);
        if (isalnum((unsigned char)c) || c == '-' || c == '_') {
            out[i++] = (char)tolower((unsigned char)c);
            advance(tok);
        } else break;
    }
    out[i] = '\0';
}

static void parse_attr_value(eb_tokenizer_t *tok, char *out, size_t max) {
    char quote = peek(tok);
    size_t i = 0;
    if (quote == '"' || quote == '\'') {
        advance(tok);
        while (tok->pos < tok->len && i < max - 1) {
            char c = advance(tok);
            if (c == quote) break;
            out[i++] = c;
        }
    } else {
        /* An unquoted value ends at whitespace or '>' (the HTML "attribute
         * value (unquoted) state"); '/' is part of it: href=/docs. */
        while (tok->pos < tok->len && i < max - 1) {
            char c = peek(tok);
            if (isspace((unsigned char)c) || c == '>') break;
            out[i++] = advance(tok);
        }
    }
    out[i] = '\0';
}

/* mOS: only attributes the renderer reads take one of the few slots; the
 * rest (data-*, event handlers, srcset, ...) are consumed and dropped. */
static bool keep_attribute(const char *name) {
    static const char *keep[] = {"href", "id", "class", "style", "alt", "hidden", "aria-hidden",
                                 "type", "value", "placeholder", "colspan", "start", NULL};
    for (int i = 0; keep[i]; i++) if (strcmp(name, keep[i]) == 0) return true;
    return false;
}

static void parse_attributes(eb_tokenizer_t *tok, eb_html_token_t *token) {
    /* Consume every attribute even when the slots are full, so the rest of
     * the tag never leaks into the page as text. */
    while (tok->pos < tok->len) {
        skip_whitespace(tok);
        char c = peek(tok);
        if (c == '>' || c == '/' || c == '\0') break;
        char name[EB_DOM_MAX_TAG_LEN] = {0};
        size_t ni = 0;
        while (tok->pos < tok->len && ni < EB_DOM_MAX_TAG_LEN - 1) {
            c = peek(tok);
            if (c == '=' || c == '>' || c == '/' || isspace((unsigned char)c)) break;
            name[ni++] = (char)tolower((unsigned char)advance(tok));
        }
        name[ni] = '\0';
        if (ni == 0) { advance(tok); continue; }
        skip_whitespace(tok);
        char value[EB_DOM_MAX_ATTR_LEN] = {0};
        if (peek(tok) == '=') {
            advance(tok);
            skip_whitespace(tok);
            parse_attr_value(tok, value, EB_DOM_MAX_ATTR_LEN);
        }
        if (token->attr_count >= EB_DOM_MAX_ATTRS || !keep_attribute(name)) continue;
        strncpy(token->attrs[token->attr_count].name, name, EB_DOM_MAX_TAG_LEN - 1);
        strncpy(token->attrs[token->attr_count].value, value, EB_DOM_MAX_ATTR_LEN - 1);
        token->attr_count++;
    }
}

eb_html_token_t eb_tokenizer_next(eb_tokenizer_t *tok) {
    eb_html_token_t token;
    memset(&token, 0, sizeof(token));
    if (!tok || tok->pos >= tok->len) { token.type = EB_TOK_EOF; return token; }

    if (tag_opens_at(tok, tok->pos)) {
        advance(tok);
        if (starts_with(tok, "!DOCTYPE") || starts_with(tok, "!doctype")) {
            token.type = EB_TOK_DOCTYPE;
            while (tok->pos < tok->len && advance(tok) != '>') {}
            return token;
        }
        if (starts_with(tok, "!--")) {
            tok->pos += 3;
            token.type = EB_TOK_COMMENT;
            size_t ti = 0;
            while (tok->pos < tok->len) {
                if (starts_with(tok, "-->")) { tok->pos += 3; break; }
                char c = advance(tok);
                if (ti < EB_DOM_MAX_TEXT_LEN - 1) token.text[ti++] = c;
            }
            token.text[ti] = '\0';
            return token;
        }
        if (peek(tok) == '/') {
            advance(tok);
            token.type = EB_TOK_END_TAG;
            parse_tag_name(tok, token.tag, EB_DOM_MAX_TAG_LEN);
            while (tok->pos < tok->len && advance(tok) != '>') {}
            return token;
        }
        token.type = EB_TOK_START_TAG;
        parse_tag_name(tok, token.tag, EB_DOM_MAX_TAG_LEN);
        parse_attributes(tok, &token);
        skip_whitespace(tok);
        if (peek(tok) == '/') { advance(tok); token.type = EB_TOK_SELF_CLOSING_TAG; }
        if (peek(tok) == '>') advance(tok);
        if (token.type == EB_TOK_START_TAG && eb_html_is_void_element(token.tag))
            token.type = EB_TOK_SELF_CLOSING_TAG;
        return token;
    }

    token.type = EB_TOK_TEXT;
    size_t ti = 0;
    while (tok->pos < tok->len && ti < EB_DOM_MAX_TEXT_LEN - 1) {
        if (tag_opens_at(tok, tok->pos)) break;
        token.text[ti++] = advance(tok);
    }
    /* mOS: a full buffer ends before a UTF-8 sequence, never inside one */
    if (ti == EB_DOM_MAX_TEXT_LEN - 1 && tok->pos < tok->len &&
        ((unsigned char)tok->input[tok->pos] & 0xc0) == 0x80) {
        size_t back = ti;
        while (back > 0 && ((unsigned char)token.text[back - 1] & 0xc0) == 0x80) back--;
        if (back > 0 && ((unsigned char)token.text[back - 1] & 0xc0) == 0xc0) back--;
        if (back > 0) { tok->pos -= ti - back; ti = back; }
    }
    token.text[ti] = '\0';
    return token;
}

/* Reads up to the matching end tag. Content past the text cap is skipped,
 * never tokenized as markup. A NULL parent, script or style (mOS reads CSS
 * from the raw source) keeps no text node. */
static void parse_raw_text_content(eb_tokenizer_t *tok, const char *tag, eb_dom_node_t *parent) {
    char end_tag[EB_DOM_MAX_TAG_LEN + 4];
    snprintf(end_tag, sizeof(end_tag), "</%s", tag);
    size_t end_len = strlen(end_tag);
    char buf[EB_DOM_MAX_TEXT_LEN] = {0};
    size_t bi = 0;
    while (tok->pos < tok->len) {
        if (tok->pos + end_len <= tok->len &&
            strncasecmp(tok->input + tok->pos, end_tag, end_len) == 0) {
            tok->pos += end_len;
            while (tok->pos < tok->len && tok->input[tok->pos++] != '>') {}
            break;
        }
        char c = tok->input[tok->pos++];
        if (bi < EB_DOM_MAX_TEXT_LEN - 1) buf[bi++] = c;
    }
    buf[bi] = '\0';
    if (!parent || strcmp(tag, "script") == 0 || strcmp(tag, "style") == 0) return;
    if (bi > 0) {
        eb_dom_node_t *txt = eb_dom_create_text(buf);
        if (txt && !eb_dom_append_child(parent, txt)) eb_dom_destroy(txt);
    }
}

eb_dom_node_t *eb_html_parse(const char *html, size_t len) {
    if (!html || len == 0) return NULL;
    eb_dom_node_t *doc = eb_dom_create_document();
    if (!doc) return NULL;
    eb_tokenizer_t tok;
    eb_tokenizer_init(&tok, html, len);
    eb_dom_node_t *stack[256];
    int stack_top = 0;
    bool space = false;
    stack[stack_top] = doc;

    while (1) {
        eb_html_token_t token = eb_tokenizer_next(&tok);
        if (token.type == EB_TOK_EOF) break;
        eb_dom_node_t *current = stack[stack_top];
        switch (token.type) {
            case EB_TOK_DOCTYPE: break;
            case EB_TOK_START_TAG: {
                eb_dom_node_t *el = eb_dom_create_element(token.tag);
                if (el && !eb_dom_append_child(current, el)) { eb_dom_destroy(el); el = NULL; }
                if (!el) {
                    if (is_raw_text_element(token.tag)) parse_raw_text_content(&tok, token.tag, NULL);
                    break;
                }
                el->space_before = space;
                space = false;
                for (int i = 0; i < token.attr_count; i++)
                    eb_dom_set_attribute(el, token.attrs[i].name, token.attrs[i].value);
                if (is_raw_text_element(token.tag))
                    parse_raw_text_content(&tok, token.tag, el);
                else if (stack_top < 255)
                    stack[++stack_top] = el;
                break;
            }
            case EB_TOK_SELF_CLOSING_TAG: {
                eb_dom_node_t *el = eb_dom_create_element(token.tag);
                if (!el) break;
                if (!eb_dom_append_child(current, el)) { eb_dom_destroy(el); break; }
                el->space_before = space;
                space = false;
                for (int i = 0; i < token.attr_count; i++)
                    eb_dom_set_attribute(el, token.attrs[i].name, token.attrs[i].value);
                break;
            }
            case EB_TOK_END_TAG: {
                for (int i = stack_top; i > 0; i--) {
                    if (strcmp(stack[i]->tag, token.tag) == 0) { stack_top = i - 1; break; }
                }
                break;
            }
            case EB_TOK_TEXT: {
                bool only_space = true;
                for (size_t i = 0; token.text[i]; i++) {
                    if (!isspace((unsigned char)token.text[i])) { only_space = false; break; }
                }
                /* mOS: whitespace between tags costs no node; the next node
                 * carries it, so "<b>a</b> <i>b</i>" keeps its space. */
                if (only_space) { space = true; break; }
                eb_dom_node_t *txt = eb_dom_create_text(token.text);
                if (txt && !eb_dom_append_child(current, txt)) { eb_dom_destroy(txt); txt = NULL; }
                if (txt) txt->space_before = space;
                space = false;
                break;
            }
            case EB_TOK_COMMENT: break; /* mOS: comments are never rendered */
            default: break;
        }
    }
    return doc;
}
