// Latin faces on SD. Inflate only the selected size into PSRAM.
// See fonts/build.py for the little-endian directory and glyph format.
#include "mos_reader.h"
#include "esp_heap_caps.h"
#include <algorithm>
#include <cstring>
#include <zlib.h>

#include "fontpack_sd.h"
#include <cstdio>
#include <memory>

namespace {
struct Strike {
    uint16_t face, size;
    uint32_t offset, length, bytes;
};
struct Glyph {
    uint16_t cp;
    uint8_t advance, width, height;
    int8_t left, bottom;
    uint8_t reserved;
    uint32_t offset;
};
static_assert(sizeof(Strike) == 16 && sizeof(Glyph) == 12);
struct Face {
    lv_font_t font;
    uint16_t count;
    const Glyph* glyphs;
    const uint8_t* pixels;
};

bool metrics(const lv_font_t* font, lv_font_glyph_dsc_t* g, uint32_t cp, uint32_t) {
    const auto* face = static_cast<const Face*>(font->dsc);
    const auto* end = face->glyphs + face->count;
    const auto* it = std::lower_bound(face->glyphs, end, cp,
        [](const Glyph& a, uint32_t b) { return a.cp < b; });
    if (it == end || it->cp != cp) return false;
    g->gid.index = it - face->glyphs;
    g->adv_w = it->advance;
    g->box_w = it->width;
    g->box_h = it->height;
    g->ofs_x = it->left;
    g->ofs_y = it->bottom;
    g->format = LV_FONT_GLYPH_FORMAT_A2;
    return true;
}

const void* bitmap(lv_font_glyph_dsc_t* g, lv_draw_buf_t* out) {
    const auto* face = static_cast<const Face*>(g->resolved_font->dsc);
    if (!out || !out->data || g->gid.index >= face->count) return nullptr;
    const auto& glyph = face->glyphs[g->gid.index];
    const uint8_t* src = face->pixels + glyph.offset;
    const size_t stride = out->header.stride;
    if (stride < glyph.width || stride * glyph.height > out->data_size) return nullptr;
    unsigned n = 0;
    for (int y = 0; y < glyph.height; ++y)
        for (int x = 0; x < glyph.width; ++x, ++n)
            out->data[y*stride+x] = 85 * ((src[n/4] >> (2*(n%4))) & 3);
    return out;
}
}

// Owned by the book session. Do not free it until background layout stops.
lv_font_t* reader_noto_open(int id, int size, const lv_font_t* fallback) {
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(SD_PATH_FONTS "/noto/noto.bin", "rb"), fclose);
    if (!file || fseek(file.get(), 0, SEEK_END)) return nullptr;
    const long total = ftell(file.get());
    uint32_t count;
    if (total < 4 || fseek(file.get(), 0, SEEK_SET) ||
        fread(&count, sizeof(count), 1, file.get()) != 1 ||
        count > (total - 4u) / sizeof(Strike)) return nullptr;
    const size_t header = sizeof(count) + count * sizeof(Strike);
    for (unsigned i = 0; i < count; ++i) {
        Strike s;
        if (fread(&s, sizeof(s), 1, file.get()) != 1) return nullptr;
        if (s.face != id || s.size != size) continue;
        // Bound the working set per strike, independently of bundle length.
        if (s.offset > total-header || s.length > total-header-s.offset ||
            !s.length || s.length > 544*1024 || s.bytes < 4 || s.bytes > 512*1024 ||
            fseek(file.get(), header + s.offset, SEEK_SET)) return nullptr;
        constexpr auto caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        std::unique_ptr<uint8_t, decltype(&heap_caps_free)> packed(
            static_cast<uint8_t*>(heap_caps_malloc(s.length, caps)), heap_caps_free);
        if (!packed || fread(packed.get(), 1, s.length, file.get()) != s.length) return nullptr;
        file.reset();
        auto* face = static_cast<Face*>(heap_caps_calloc(1, sizeof(Face) + s.bytes, caps));
        if (!face) return nullptr;
        auto* raw = reinterpret_cast<uint8_t*>(face+1);
        uLongf bytes = s.bytes;
        if (uncompress(raw, &bytes, packed.get(), s.length) != Z_OK ||
            bytes != s.bytes || raw[2] <= raw[3] || raw[2] > 128) {
            heap_caps_free(face);
            return nullptr;
        }
        memcpy(&face->count, raw, sizeof(face->count));
        size_t start = 4 + face->count*sizeof(Glyph);
        if (!face->count || start > bytes) { heap_caps_free(face); return nullptr; }
        face->glyphs = reinterpret_cast<const Glyph*>(raw+4);
        face->pixels = raw+start;
        for (int j = 0; j < face->count; ++j) {
            const auto& g = face->glyphs[j];
            if ((j && g.cp <= face->glyphs[j-1].cp) || g.width > 128 ||
                g.height > raw[2] || g.advance > 128 || g.bottom < -raw[3] ||
                g.bottom + g.height > raw[2] - raw[3] ||
                g.offset > bytes-start || (g.width*g.height+3u)/4 > bytes-start-g.offset) {
                heap_caps_free(face);
                return nullptr;
            }
        }
        auto& font = face->font;
        font.dsc = face;
        font.get_glyph_dsc = metrics;
        font.get_glyph_bitmap = bitmap;
        font.fallback = fallback;
        font.base_line = std::max<int>(raw[3], fallback ? fallback->base_line : 0);
        font.line_height = font.base_line + std::max<int>(raw[2]-raw[3],
            fallback ? fallback->line_height - fallback->base_line : 0);
        return &font;
    }
    return nullptr;
}
