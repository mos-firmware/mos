/* Bounded JSON reader: recursive descent, arena of nodes, unescape into scratch. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mos_json.h"

typedef struct {
    mos_json_doc_t* doc;
    const char* p;
    const char* end;
    int depth;
} parser_t;

static void set_error(mos_json_doc_t* doc, const char* message) {
    if (doc->error[0] == '\0') {
        snprintf(doc->error, sizeof(doc->error), "%s", message);
    }
}

static void skip_ws(parser_t* ps) {
    while (ps->p < ps->end) {
        char c = *ps->p;
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            break;
        }
        ++ps->p;
    }
}

static bool scratch_reserve(mos_json_doc_t* doc, uint32_t bytes) {
    if (doc->scratch_used + bytes > sizeof(doc->scratch)) {
        set_error(doc, "string table overflow");
        return false;
    }
    return true;
}

static bool hex_value(char c, uint32_t* out) {
    if (c >= '0' && c <= '9') {
        *out = (uint32_t)(c - '0');
        return true;
    }
    if (c >= 'a' && c <= 'f') {
        *out = (uint32_t)(c - 'a' + 10);
        return true;
    }
    if (c >= 'A' && c <= 'F') {
        *out = (uint32_t)(c - 'A' + 10);
        return true;
    }
    return false;
}

static bool read_hex4(parser_t* ps, uint32_t* out) {
    if (ps->end - ps->p < 4) {
        return false;
    }
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        uint32_t digit = 0;
        if (!hex_value(ps->p[i], &digit)) {
            return false;
        }
        value = (value << 4) | digit;
    }
    ps->p += 4;
    *out = value;
    return true;
}

static bool append_utf8(char* out, uint32_t* used, uint32_t cp) {
    char tmp[4];
    uint32_t n = 0;
    if (cp < 0x80) {
        tmp[n++] = (char)cp;
    } else if (cp < 0x800) {
        tmp[n++] = (char)(0xC0 | (cp >> 6));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        tmp[n++] = (char)(0xE0 | (cp >> 12));
        tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x110000) {
        tmp[n++] = (char)(0xF0 | (cp >> 18));
        tmp[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        return false;
    }
    for (uint32_t i = 0; i < n; ++i) {
        out[(*used)++] = tmp[i];
    }
    return true;
}

/* Parses a string at ps->p (on the opening quote) into the scratch arena. */
static bool parse_string(parser_t* ps, const char** out, uint32_t* out_len) {
    mos_json_doc_t* doc = ps->doc;
    ++ps->p; /* opening quote */
    if (!scratch_reserve(doc, 1)) {
        return false;
    }
    char* start = &doc->scratch[doc->scratch_used];
    uint32_t used = 0;
    while (ps->p < ps->end) {
        unsigned char c = (unsigned char)*ps->p++;
        if (c == '"') {
            /* NUL terminate for convenience; length excludes it. */
            if (!scratch_reserve(doc, used + 1)) {
                return false;
            }
            doc->scratch_used += used + 1;
            doc->scratch[doc->scratch_used - 1] = '\0';
            *out = start;
            *out_len = used;
            return true;
        }
        if (c == '\\') {
            if (ps->p >= ps->end) {
                set_error(doc, "truncated escape");
                return false;
            }
            char e = *ps->p++;
            switch (e) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                uint32_t cp = 0;
                if (!read_hex4(ps, &cp)) {
                    set_error(doc, "bad \\u escape");
                    return false;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (ps->end - ps->p < 6 || ps->p[0] != '\\' || ps->p[1] != 'u') {
                        set_error(doc, "unpaired surrogate");
                        return false;
                    }
                    ps->p += 2;
                    uint32_t low = 0;
                    if (!read_hex4(ps, &low) || low < 0xDC00 || low > 0xDFFF) {
                        set_error(doc, "unpaired surrogate");
                        return false;
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                }
                if (!scratch_reserve(doc, used + 4)) {
                    return false;
                }
                char* dst = start + used;
                uint32_t n = used;
                if (!append_utf8(dst, &n, cp)) {
                    set_error(doc, "bad code point");
                    return false;
                }
                used = n;
                continue;
            }
            default:
                set_error(doc, "unknown escape");
                return false;
            }
        } else if (c < 0x20) {
            set_error(doc, "control character in string");
            return false;
        }
        if (!scratch_reserve(doc, used + 1)) {
            return false;
        }
        start[used++] = (char)c;
    }
    set_error(doc, "unterminated string");
    return false;
}

static bool number_char(char c) {
    return (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' ||
           c == 'e' || c == 'E';
}

static bool parse_number(parser_t* ps, mos_json_node_t* node) {
    const char* start = ps->p;
    while (ps->p < ps->end && number_char(*ps->p)) {
        ++ps->p;
    }
    size_t len = (size_t)(ps->p - start);
    if (len == 0 || len >= 32) {
        set_error(ps->doc, "bad number");
        return false;
    }
    char text[32];
    memcpy(text, start, len);
    text[len] = '\0';
    node->type = MOS_JSON_NUMBER;
    /* Parse as double, keep integral values as int64. */
    char* end = NULL;
    double value = strtod(text, &end);
    if (end == text || (end && *end != '\0')) {
        set_error(ps->doc, "bad number");
        return false;
    }
    node->integer = 0;
    node->is_int = false;
    if (strchr(text, '.') == NULL && strchr(text, 'e') == NULL &&
        strchr(text, 'E') == NULL) {
        char* iend = NULL;
        long long iv = strtoll(text, &iend, 10);
        if (iend == text || (iend && *iend != '\0')) {
            set_error(ps->doc, "bad integer");
            return false;
        }
        node->integer = (int64_t)iv;
        node->is_int = true;
    } else {
        node->integer = (int64_t)value;
    }
    return true;
}

static int32_t new_node(mos_json_doc_t* doc, mos_json_type_t type) {
    if (doc->count >= MOS_JSON_MAX_NODES) {
        set_error(doc, "document too large");
        return -1;
    }
    int32_t index = doc->count++;
    mos_json_node_t* node = &doc->nodes[index];
    memset(node, 0, sizeof(*node));
    node->type = type;
    node->first_child = -1;
    node->next_sibling = -1;
    return index;
}

static int32_t parse_value(parser_t* ps);

static bool parse_container(parser_t* ps, int32_t node, bool object) {
    mos_json_doc_t* doc = ps->doc;
    char close = object ? '}' : ']';
    ++ps->p; /* opening brace */
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == close) {
        ++ps->p;
        return true;
    }
    int32_t last = -1;
    for (;;) {
        const char* key = NULL;
        uint32_t key_len = 0;
        skip_ws(ps);
        if (object) {
            if (ps->p >= ps->end || *ps->p != '"') {
                set_error(doc, "expected object key");
                return false;
            }
            if (!parse_string(ps, &key, &key_len)) {
                return false;
            }
            skip_ws(ps);
            if (ps->p >= ps->end || *ps->p != ':') {
                set_error(doc, "expected ':'");
                return false;
            }
            ++ps->p;
        }
        int32_t child = parse_value(ps);
        if (child < 0) {
            return false;
        }
        if (object) {
            doc->nodes[child].key = key;
            doc->nodes[child].key_len = key_len;
        }
        if (last >= 0) {
            doc->nodes[last].next_sibling = child;
        } else {
            doc->nodes[node].first_child = child;
        }
        last = child;
        skip_ws(ps);
        if (ps->p >= ps->end) {
            set_error(doc, "unterminated container");
            return false;
        }
        if (*ps->p == ',') {
            ++ps->p;
            continue;
        }
        if (*ps->p == close) {
            ++ps->p;
            return true;
        }
        set_error(doc, object ? "expected ',' or '}'" : "expected ',' or ']'");
        return false;
    }
}

static int32_t parse_value(parser_t* ps) {
    mos_json_doc_t* doc = ps->doc;
    if (ps->depth >= MOS_JSON_MAX_DEPTH) {
        set_error(doc, "nesting too deep");
        return -1;
    }
    skip_ws(ps);
    if (ps->p >= ps->end) {
        set_error(doc, "unexpected end of document");
        return -1;
    }
    char c = *ps->p;
    if (c == '{' || c == '[') {
        bool object = c == '{';
        int32_t node = new_node(doc, object ? MOS_JSON_OBJECT : MOS_JSON_ARRAY);
        if (node < 0) {
            return -1;
        }
        ++ps->depth;
        bool ok = parse_container(ps, node, object);
        --ps->depth;
        return ok ? node : -1;
    }
    if (c == '"') {
        int32_t node = new_node(doc, MOS_JSON_STRING);
        if (node < 0) {
            return -1;
        }
        const char* str = NULL;
        uint32_t len = 0;
        if (!parse_string(ps, &str, &len)) {
            return -1;
        }
        doc->nodes[node].str = str;
        doc->nodes[node].len = len;
        return node;
    }
    if (c == 't' && ps->end - ps->p >= 4 && memcmp(ps->p, "true", 4) == 0) {
        ps->p += 4;
        int32_t node = new_node(doc, MOS_JSON_BOOL);
        if (node >= 0) {
            doc->nodes[node].boolean = true;
        }
        return node;
    }
    if (c == 'f' && ps->end - ps->p >= 5 && memcmp(ps->p, "false", 5) == 0) {
        ps->p += 5;
        int32_t node = new_node(doc, MOS_JSON_BOOL);
        if (node >= 0) {
            doc->nodes[node].boolean = false;
        }
        return node;
    }
    if (c == 'n' && ps->end - ps->p >= 4 && memcmp(ps->p, "null", 4) == 0) {
        ps->p += 4;
        return new_node(doc, MOS_JSON_NULL);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        int32_t node = new_node(doc, MOS_JSON_NUMBER);
        if (node < 0) {
            return -1;
        }
        if (!parse_number(ps, &doc->nodes[node])) {
            return -1;
        }
        return node;
    }
    set_error(doc, "unexpected character");
    return -1;
}

int32_t mos_json_parse(mos_json_doc_t* doc, const char* text, size_t len) {
    if (doc == NULL || text == NULL) {
        return -1;
    }
    memset(doc, 0, sizeof(*doc));
    doc->nodes[0].first_child = -1;
    doc->nodes[0].next_sibling = -1;
    parser_t ps = {.doc = doc, .p = text, .end = text + len, .depth = 0};
    int32_t root = parse_value(&ps);
    if (root < 0) {
        return -1;
    }
    skip_ws(&ps);
    if (ps.p != ps.end) {
        set_error(doc, "trailing data");
        return -1;
    }
    return root;
}

int32_t mos_json_member(const mos_json_doc_t* doc, int32_t object, const char* key) {
    if (doc == NULL || key == NULL || object < 0 || object >= doc->count ||
        doc->nodes[object].type != MOS_JSON_OBJECT) {
        return -1;
    }
    if (doc->nodes[object].first_child < 0) {
        return -1;
    }
    size_t key_len = strlen(key);
    for (int32_t child = doc->nodes[object].first_child; child >= 0;
         child = doc->nodes[child].next_sibling) {
        const mos_json_node_t* node = &doc->nodes[child];
        if (node->key != NULL && node->key_len == key_len &&
            memcmp(node->key, key, key_len) == 0) {
            return child;
        }
    }
    return -1;
}

const char* mos_json_string(const mos_json_doc_t* doc, int32_t node, uint32_t* len) {
    if (doc == NULL || node < 0 || node >= doc->count ||
        doc->nodes[node].type != MOS_JSON_STRING) {
        return NULL;
    }
    if (len != NULL) {
        *len = doc->nodes[node].len;
    }
    return doc->nodes[node].str;
}

bool mos_json_int(const mos_json_doc_t* doc, int32_t node, int64_t* out) {
    if (doc == NULL || node < 0 || node >= doc->count ||
        doc->nodes[node].type != MOS_JSON_NUMBER || !doc->nodes[node].is_int) {
        return false;
    }
    if (out != NULL) {
        *out = doc->nodes[node].integer;
    }
    return true;
}

int32_t mos_json_array_first(const mos_json_doc_t* doc, int32_t array) {
    if (doc == NULL || array < 0 || array >= doc->count ||
        doc->nodes[array].type != MOS_JSON_ARRAY) {
        return -1;
    }
    return doc->nodes[array].first_child;
}

int32_t mos_json_next(const mos_json_doc_t* doc, int32_t node) {
    if (doc == NULL || node < 0 || node >= doc->count) {
        return -1;
    }
    return doc->nodes[node].next_sibling;
}
