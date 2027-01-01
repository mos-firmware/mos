/* One decode in flight. The UI copies the finished thumbnail, so neither a
 * book close nor a page change can leave the worker with a widget pointer. */
#include "mos_reader.h"
#include "business/reader/epub_document.h"
#include "business/reader/ebook_document.h"
#include "business/reader/book_library.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include <algorithm>
#include <atomic>
#include <cstring>

#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_SIMD
#define STBI_MAX_DIMENSIONS 4096
#define STBI_MALLOC(n) heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define STBI_REALLOC(p,n) heap_caps_realloc(p,n,MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define STBI_FREE(p) heap_caps_free(p)
#define STB_IMAGE_IMPLEMENTATION
#include "infra/image/jpeg/stb_image.h"

namespace {
constexpr int W = MOS_COVER_W, H = MOS_COVER_H;
enum State { Idle, Working, Done };
std::atomic<State> state{Idle};
char path[512];
uint8_t* pixels;
bool valid;

char title[128], author[96];

template<size_t N>
void copy_text(char (&dst)[N], const std::string& text) {
    size_t n = std::min(N - 1, text.size());
    while (n && n < text.size() && (uint8_t(text[n]) & 0xc0) == 0x80) --n;
    memcpy(dst, text.data(), n);
    dst[n] = 0;
}

bool load(std::vector<uint8_t>& data) {
    if (DetectFormatByPath(path) == BookFormat::kEbook) {
        EbookDocument doc;
        if (!doc.Open(path)) return false;
        copy_text(title, doc.Title());
        copy_text(author, doc.Author());
        return doc.LoadCoverBytes(data);
    }
    EpubDocument doc;
    if (!doc.Open(path, false)) return false;
    copy_text(title, doc.Title());
    copy_text(author, doc.Author());
    constexpr size_t limit = 1536 * 1024;
    if (doc.LoadCoverBytes(data, limit) && data.size() >= 4 &&
        ((data[0] == 0xff && data[1] == 0xd8) || !memcmp(data.data(), "\x89PNG", 4)))
        return true;

    // Some EPUBs declare a cover XHTML page, or only put an image on the
    // first page. The stock parser resolves img and SVG hrefs relative to it.
    std::string href;
    if (doc.SpineCount()) {
        doc.StreamChapterBlocks(0, [&](ContentBlock&& block) {
            if (block.kind == ContentKind::kImage) href = block.image_href;
            return href.empty() && block.text.empty();
        });
    }
    return !href.empty() && doc.LoadItemBytes(href.c_str(), data, limit);
}

template<class Sample>
void render(int w, int h, Sample sample) {
    const int dw = std::clamp(w * H / h, 1, W);
    const int dh = std::clamp(h * W / w, 1, H);
    memset(pixels, 255, W * H);
    static constexpr int threshold[] = {0,8,2,10,12,4,14,6,3,11,1,9,15,7,13,5};
    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            int gray = sample((2*x+1)*w/(2*dw), (2*y+1)*h/(2*dh));
            pixels[(y + (H-dh)/2)*W + x + (W-dw)/2] =
                gray > threshold[(y%4)*4+x%4]*16+7 ? 255 : 0;
        }
    }
}

bool decode() {
    title[0] = author[0] = 0;
    std::vector<uint8_t> data;
    if (!load(data) || data.size() < 8) return false;
    // EbookDocument also returns native monochrome or grayscale cover data.
    bool mono = !memcmp(data.data(), "A2I1", 4);
    if (mono || !memcmp(data.data(), "EBGR", 4) || !memcmp(data.data(), "A2L8", 4)) {
        int width = data[4] | (data[5] << 8), height = data[6] | (data[7] << 8);
        size_t offset = mono ? 20 : 8;
        if (!width || !height || data.size() < offset) return false;
        size_t stride = mono ? data[8] | (data[9] << 8) : width;
        if (stride < (size_t(width)+7)/8 || stride > (data.size()-offset)/height) return false;
        render(width, height, [&](int x, int y) -> int {
            const uint8_t* row = data.data() + offset + y*stride;
            return mono ? ((row[x/8] & (128 >> (x%8))) ? 255 : 0) : row[x];
        });
        return true;
    }
    int w, h, channels;
    if (!stbi_info_from_memory(data.data(), data.size(), &w, &h, &channels) ||
        w <= 0 || h <= 0 || w * h > 3200000) return false;
    auto* src = stbi_load_from_memory(data.data(), data.size(), &w, &h, &channels, 2);
    if (!src) return false;
    render(w, h, [&](int x, int y) {
        auto* p = src + 2 * (y*w+x);
        return 255 - (255 - p[0]) * p[1] / 255;
    });
    stbi_image_free(src);
    return true;
}

void worker(void*) {
    try { valid = decode(); }
    catch (...) { valid = false; }
    state.store(Done);
    vTaskDeleteWithCaps(nullptr);
}
}

extern "C" int mos_reader_cover(mos_reader_book_t* book, uint8_t* dest) {
    if (!book || !dest) return -1;
    const char* file = book->path;
    BookFormat format = DetectFormatByPath(file);
    if (format != BookFormat::kEbook && format != BookFormat::kEpub) return -1;
    if (state.load() == Working) return 0;
    if (state.load() == Done) {
        state.store(Idle);
        if (!strcmp(path, file)) {
            if (author[0]) strcpy(book->author, author);
            // Some OPFs repeat the author as the title. Preserve the more
            // descriptive filename in that case.
            if (title[0] && strcmp(title, author) && !strstr(book->title, title))
                strcpy(book->title, title);
            if (valid) memcpy(dest, pixels, W*H);
            return valid ? 1 : -1;
        }
    }
    if (strlen(file) >= sizeof(path)) return -1;
    if (!pixels) pixels = static_cast<uint8_t*>(STBI_MALLOC(W*H));
    if (!pixels) return -1;
    strcpy(path, file);
    state.store(Working);
    if (xTaskCreatePinnedToCoreWithCaps(worker, "mos_cover", 32768, nullptr, 2, nullptr,
            tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) return 0;
    state.store(Idle);
    return -1;
}
