// mOS native reader glue: wraps the stock CloudZao reader engine (read-only
// vendor sources compiled in place by this component) behind a small C API.
// The screens live in the shell; this file owns book state and page rasters.

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <esp_log.h>
#include <esp_heap_caps.h>
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <esp_timer.h>
#include <lvgl.h>

#include "mos_reader.h"
#include "mos_hal.h"
#include "mos_reading_context.h"
#include "mos_services.h"

#include "business/reader/book_library.h"
#include "business/reader/book_session.h"
#include "business/reader/page_text_raster.h"
#include "business/reader/reader_types.h"
#include "business/reader/text_encoding.h"
#include "business/reader/text_spacing.h"
#include "business/reader/reader_page_render.h"
#include "boards/common/storage/sd_access.h"
#include "infra/tasks/task_create.h"
#include "infra/storage/sd_paths.h"
#include "ui/common/drawing/font/fontpack_lvgl.h"
#include "fontpack_sd.h"
#include "ui/common/drawing/font/ttf_runtime.h"

static constexpr const char* TAG = "mos_reader";

// Vendor OpenTxt has an 8.3 KiB RISC-V frame. Keep it off the UI stack.
enum class OpenOutcome { kOk, kFailed, kResource };
struct ReaderOpenJob {
    BookSession* session;
    const BookInfo* info;
    SemaphoreHandle_t done;
    OpenOutcome result;
};
static OpenOutcome TryOpenSession(BookSession* session, const BookInfo& info) {
    try { return session->Open(info) ? OpenOutcome::kOk : OpenOutcome::kFailed; }
    catch (const std::bad_alloc&) { return OpenOutcome::kResource; }
    catch (...) { return OpenOutcome::kFailed; }
}
static void ReaderOpenTask(void* context) {
    ReaderOpenJob* job = static_cast<ReaderOpenJob*>(context);
    job->result = TryOpenSession(job->session, *job->info);
    SemaphoreHandle_t done = job->done;
    xSemaphoreGive(done);
    // No access to the caller-owned job after signaling completion.
    vTaskDeleteWithCaps(nullptr);
}
static OpenOutcome OpenSessionReservedStack(BookSession* session, const BookInfo& info) {
    if (info.format != BookFormat::kTxt) return TryOpenSession(session, info);
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (!done) return OpenOutcome::kResource;
    ReaderOpenJob job{session, &info, done, OpenOutcome::kFailed};
    if (xTaskCreatePinnedToCoreWithCaps(ReaderOpenTask, "reader_txt_open", 24 * 1024,
            &job, 3, nullptr, tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        vSemaphoreDelete(done);
        return OpenOutcome::kResource;
    }
    xSemaphoreTake(done, portMAX_DELAY);
    const OpenOutcome result = job.result;
    vSemaphoreDelete(done);
    return result;
}


static std::unique_ptr<BookSession> s_session;
static const lv_font_t* s_font = nullptr;
static const lv_font_t* s_typeface = nullptr;
lv_font_t* reader_noto_open(int id, int size, const lv_font_t* fallback);
static int s_noto_id = -1;
static char s_vector_path[256];
using VectorFont = std::unique_ptr<TtfRuntime, decltype(&TtfRuntimeClose)>;
static VectorFont s_vector(nullptr, TtfRuntimeClose);
static lv_font_t s_vector_view;
using NotoFont = std::unique_ptr<lv_font_t, decltype(&heap_caps_free)>;
static NotoFont s_noto(nullptr, heap_caps_free);
static int s_font_size = 30;
static RasterImage s_raster;
static std::string s_error;
static std::string s_title;
static std::string s_author;
static int s_view_w = 636;
static int s_view_h = 1140;
static bool s_inited = false;
static mos_reading_identity_t s_identity;
static bool s_identity_valid = false;

// The 18/28/36 pack faces contain Latin glyphs only. Keep private copies
// so a book can fall back to the full 25/30 px face without changing the
// shared fontpack objects used by the rest of the UI.
static const lv_font_t* WithBookFallback(const lv_font_t* font, int size) {
    if (!font || (size != 18 && size != 28 && size < 36)) return font;
    struct FontCopy { lv_font_t font{}; bool ready = false; };
    static FontCopy copies[8];
    const int index = size == 18 ? 0 : size == 28 ? 1 : size == 36 ? 2 : size == 40 ? 3 :
                      size == 44 ? 4 : size == 48 ? 5 : size == 56 ? 6 : 7;
    FontCopy& copy = copies[index];
    if (copy.ready) return &copy.font;
    const lv_font_t* fallback = fontpack_lv_font_get(size >= 36 ? 30 : 25, 2);
    if (!fallback) return font;
    copy.font = *font;
    copy.font.fallback = fallback;
    // Include the fallback's ascent and descent in the line box. This also
    // keeps CJK glyphs aligned and unclipped in the page raster.
    const int ascent = std::max<int>(font->line_height - font->base_line,
                                     fallback->line_height - fallback->base_line);
    const int descent = std::max<int>(font->base_line, fallback->base_line);
    copy.font.line_height = ascent + descent;
    copy.font.base_line = descent;
    copy.ready = true;
    return &copy.font;
}

static void SetError(const char* text) {
    s_error = text ? text : "mReader error";
}

static const lv_font_t* PickFont(int requested, int* selected_size) {
    // The stock font pack has 18/25/28/30/36 @ 2bpp. Nearest available.
    static constexpr int kSizes[] = {25, 28, 30, 36, 18};
    int want = requested > 0 ? requested : 30;
    if (selected_size) *selected_size = 0;
    if (want <= UINT16_MAX) {
        if (const lv_font_t* f = fontpack_lv_font_get(static_cast<uint16_t>(want), 2)) {
            if (selected_size) *selected_size = want;
            return WithBookFallback(f, want);
        }
    }
    int best = 0;
    int best_delta = INT_MAX;
    for (int size : kSizes) {
        if (fontpack_lv_font_get(static_cast<uint16_t>(size), 2) != nullptr) {
            const int delta = size > want ? size - want : want - size;
            if (delta < best_delta) {
                best_delta = delta;
                best = size;
            }
        }
    }
    if (best > 0) {
        if (selected_size) *selected_size = best;
        return WithBookFallback(fontpack_lv_font_get(static_cast<uint16_t>(best), 2), best);
    }
    return nullptr;
}

static bool RenderCurrent() {
    if (!s_session || !s_session->IsOpen() || !s_font) return false;
    const Page* page = s_session->CurrentPageData();
    if (!page) {
        s_raster.Reset();
        return false;
    }
    RasterImage out;
    if (!RasterPageTextToL8(*page, s_font, s_session->LineSpacingPercent(),
                            s_session->ParaGap(), s_view_w, s_view_h, 0, out, false,
                            nullptr, s_session->Style(), nullptr) ||
        out.empty()) {
        s_raster.Reset();
        return false;
    }
    s_raster = std::move(out);
    return true;
}

static void PublishCard() {
    if (!s_session || !s_session->IsOpen()) return;
    // A few OPFs put only the author in dc:title. If that is exactly
    // the filename's author suffix, display the book part on Home. Keep
    // the session title unchanged so existing Notes paths stay stable.
    const auto& path = s_session->Info().path;
    const std::string filename = TitleFromPath(path.c_str());
    const size_t split = filename.rfind(" - ");
    const bool author_only = split != std::string::npos && split > 0 &&
                             filename.compare(split + 3, std::string::npos, s_title) == 0;
    mos_svc_settings_set("reader.title", author_only ? filename.substr(0, split).c_str() : s_title.c_str());
    mos_svc_settings_set("reader.path", s_session->Info().path.c_str());
    const std::string chapter = s_session->CurrentTocTitle();
    mos_svc_settings_set("reader.chapter", chapter.c_str());
    int percent = mos_reader_progress_x10() / 10;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    mos_svc_settings_set_int("reader.percent", percent);
}

static void PublishReadingContext() {
    if (!s_session || !s_session->IsOpen()) {
        mos_reading_context_clear();
        return;
    }
    mos_reading_context_update_t update{};
    update.book_id = (s_identity_valid && s_identity.has_id) ? s_identity.book_id : nullptr;
    update.title = (s_identity_valid && s_identity.has_title) ? s_identity.title : s_title.c_str();
    update.author = (s_identity_valid && s_identity.has_author) ? s_identity.author : s_author.c_str();
    const std::string chapter = s_session->CurrentTocTitle();
    update.chapter_title = chapter.c_str();
    update.chapter_index = s_session->ChapterIndex();
    const int page = s_session->CurrentPage();
    update.page = page >= 0 ? page + 1 : -1; /* public page is 1-based */
    update.offset = -1; /* native page exposes content byte anchors, not scalar text offsets */
    update.percent_x10 = mos_reader_progress_x10();
    mos_reading_context_publish(&update);
}

extern "C" const lv_font_t* mos_reader_font(int size) {
    // fontpack_lv_font_get() would start the vendor font init itself and the
    // vendor remembers a failure for the whole boot, so go through the preflight.
    if (!mos_reader_init()) return nullptr;
    if (size <= 0) size = 30;
    if (const lv_font_t* f = fontpack_lv_font_get(static_cast<uint16_t>(size), 2)) return f;
    static constexpr int kFallback[] = {30, 25, 28, 36, 18};
    for (int s : kFallback) {
        if (const lv_font_t* f = fontpack_lv_font_get(static_cast<uint16_t>(s), 2)) return f;
    }
    return nullptr;
}

extern "C" void mos_reader_set_typeface(const lv_font_t* font) {
    // The selected font is used by the next open. An open session retains its
    // own pointer until close, including for pagination and rasterization.
    s_vector_path[0] = 0;
    s_typeface = font;
    s_noto_id = -1;
}

extern "C" void mos_reader_set_noto(bool serif) {
    s_typeface = nullptr;
    s_vector_path[0] = 0;
    s_noto_id = serif ? 0 : 1;
}

extern "C" void mos_reader_set_vector_font(const char* name) {
    mos_reader_set_typeface(nullptr);
    if (name && *name && !strpbrk(name, "/\\:") && strlen(name) < 128)
        snprintf(s_vector_path, sizeof(s_vector_path), SD_PATH_FONTS "/%s", name);
}

static const char* FontSourceMessage(mos_fontsrc_t src) {
    switch (src) {
        case MOS_FONTSRC_NO_CARD: return "Insert the SD card (reader fonts are on it)";
        case MOS_FONTSRC_NO_FILE: return "Reader fonts missing: copy font.fontpack to SD /metalio/e-ink/fonts";
        case MOS_FONTSRC_BAD_FILE: return "Reader font file on the SD card is unreadable";
        case MOS_FONTSRC_NO_MEMORY: return "Not enough memory to load the reader fonts";
        default: return "No reader font available";
    }
}

// The shell asks for reader fonts from many places; do not hit the SD card on each.
static int64_t s_font_retry_after_us;

extern "C" bool mos_reader_init(void) {
    if (s_inited) return true;
    if (s_font_retry_after_us != 0 && esp_timer_get_time() < s_font_retry_after_us) return false;
    // The stock engine keeps its own SD access gate; mirror the mOS mount.
    SdAccessSetMounted(mos_hal_sd_ready());
    SdEnsureDirectory(SD_PATH_BOOKS);
    SdEnsureDirectory(SD_PATH_BOOK_STATE);
    SdEnsureDirectory(SD_PATH_BOOK_WORK);
    SdEnsureDirectory(SD_PATH_BOOK_CACHE);
    // Layouts without a font_data partition keep the pack on SD. A missing card or
    // file is a normal, recoverable state: report it and leave s_inited false so
    // the next call retries. The vendor font init below caches failure for the boot.
    const mos_fontsrc_t src = mos_fontsrc_prepare();
    if (src != MOS_FONTSRC_OK) {
        ESP_LOGW(TAG, "reader font pack not ready (%d)", static_cast<int>(src));
        SetError(FontSourceMessage(src));
        s_font_retry_after_us = esp_timer_get_time() + 2000000;
        return false;
    }
    s_font_retry_after_us = 0;
    if (!fontpack_lv_ensure_ready()) {
        ESP_LOGW(TAG, "font_data fontpack unavailable");
        SetError("No reader font available");
        return false;
    }
    int initial_size = 30;
    const auto* initial = PickFont(30, &initial_size);
    if (!initial) {
        SetError("No reader font available");
        return false;
    }
    if (!s_session) {
        s_font = initial;
        s_font_size = initial_size;
    }
    s_inited = true;
    return true;
}

extern "C" bool mos_reader_ready(void) {
    return s_inited && s_font != nullptr;
}

extern "C" void mos_reader_set_viewport(int width, int height) {
    if (width < 64) width = 64;
    if (height < 64) height = 64;
    if (width == s_view_w && height == s_view_h) return;
    s_view_w = width;
    s_view_h = height;
    if (s_session && s_session->IsOpen()) {
        // A viewport change re-paginates. The session keeps the anchor, so a
        // fresh render lands at the same source position.
        s_session->SetViewport(width, height);
        RenderCurrent();
        PublishCard();
        PublishReadingContext();
    }
}

extern "C" int mos_reader_viewport_width(void) { return s_view_w; }
extern "C" int mos_reader_viewport_height(void) { return s_view_h; }

// Opening shows a page straight from the book's source without laying out the
// whole book first (the stock "structure pending" preview). Until the layout
// below finishes, page numbers stay at 1 and Back only reaches the few pages
// turned since opening. The stock reader runs the same layout on a worker task
// once the page is idle; mOS does it here, polled from the shell's UI task.
struct LayoutJob {
    BookSession* session = nullptr;
    BookSession::LayoutAnchor anchor{};
    uint32_t generation = 0;
};

static std::atomic<bool> s_layout_busy{false};
static std::atomic<bool> s_layout_done{false};
static bool s_layout_ok;
static bool s_layout_failed;
static bool s_layout_moved;          // the page moved while the job ran
static int64_t s_layout_idle_after_us;
static BookSession::LayoutAnchor s_layout_anchor;
static constexpr int64_t kLayoutIdleUs = 1500 * 1000;
static constexpr uint32_t kLayoutStack = 16 * 1024;

static void LayoutTask(void* arg) {
    auto* job = static_cast<LayoutJob*>(arg);
    bool ok = false;
    try {
        SdAccessPermit permit;
        ok = job->session->FinishLiveRelayout(job->anchor, job->generation);
    } catch (const std::bad_alloc&) {
        ESP_LOGE(TAG, "layout: no memory");
    }
    delete job;
    s_layout_ok = ok;
    s_layout_done.store(true, std::memory_order_release);
    s_layout_busy.store(false, std::memory_order_release);
    vTaskDeleteWithCaps(nullptr);
}

// A page turn or seek: stop a running job (its anchor is now stale) and wait
// for the reader to be idle again before starting over from the new page.
static void LayoutMoved() {
    s_layout_idle_after_us = esp_timer_get_time() + kLayoutIdleUs;
    if (s_layout_busy.load(std::memory_order_acquire)) {
        s_layout_moved = true;
        if (s_session) s_session->AbortChapterLayout();
    }
}

// The session must outlive the job: cancel it and wait before closing.
static bool LayoutStop() {
    if (!s_layout_busy.load(std::memory_order_acquire)) return true;
    if (s_session) s_session->AbortChapterLayout();
    for (int i = 0; i < 1000 && s_layout_busy.load(std::memory_order_acquire); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return !s_layout_busy.load(std::memory_order_acquire);
}

static void LayoutReset() {
    s_layout_done.store(false);
    s_layout_ok = false;
    s_layout_failed = false;
    s_layout_moved = false;
    s_layout_idle_after_us = esp_timer_get_time() + kLayoutIdleUs;
}

extern "C" bool mos_reader_layout_ready(void) {
    return s_session && s_session->IsOpen() && !s_session->LiveRelayoutPending();
}

extern "C" bool mos_reader_layout_poll(void) {
    if (!s_session || !s_session->IsOpen()) return false;
    if (s_layout_done.exchange(false, std::memory_order_acquire)) {
        if (s_layout_ok && !s_layout_moved) {
            s_session->CommitLiveRelayout(s_layout_anchor);
            RenderCurrent();
            PublishCard();
            PublishReadingContext();
            ESP_LOGI(TAG, "layout done: chapter %d/%d page %d/%d", s_session->ChapterIndex() + 1,
                     s_session->ChapterCount(), s_session->CurrentPage() + 1, s_session->PageCount());
            return true;
        }
        if (!s_layout_ok && !s_layout_moved && s_session->Error() != BookReadError::kCancelled) {
            // Keep reading the preview rather than rescanning the book forever.
            ESP_LOGW(TAG, "layout failed error=%d", static_cast<int>(s_session->Error()));
            s_layout_failed = true;
        }
        s_layout_moved = false;
    }
    if (s_layout_failed || s_layout_busy.load(std::memory_order_acquire)) return false;
    if (!s_session->LiveRelayoutPending()) return false;
    if (esp_timer_get_time() < s_layout_idle_after_us) return false;
    auto* job = new (std::nothrow) LayoutJob{};
    if (!job) return false;
    s_layout_anchor = s_session->CaptureLayoutAnchor();
    job->session = s_session.get();
    job->anchor = s_layout_anchor;
    job->generation = s_session->AbortChapterLayout();
    s_layout_moved = false;
    s_layout_busy.store(true, std::memory_order_release);
    if (FirmwareCreateTask(LayoutTask, "mos_layout", kLayoutStack, job, tskIDLE_PRIORITY + 1, nullptr, 0,
                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "layout task failed");
        delete job;
        s_layout_busy.store(false);
        s_layout_failed = true;
        return false;
    }
    ESP_LOGI(TAG, "layout started");
    return false;
}

// Old cards and Montserrat have no native large bitmaps. Scale glyphs before
// layout so advances, line breaks, hit boxes and the page raster agree.
static lv_font_t enlarged;
static const lv_font_t* base_font;
static int scale_px;
static int scaled(int v) { return (v * scale_px + (v < 0 ? -18 : 18)) / 36; }

static bool large_metrics(const lv_font_t*, lv_font_glyph_dsc_t* g, uint32_t cp, uint32_t next) {
    if (!lv_font_get_glyph_dsc(base_font, g, cp, next)) return false;
    g->resolved_font = &enlarged;
    g->gid.index = cp;
    g->adv_w = scaled(g->adv_w);
    g->box_w = scaled(g->box_w);
    g->box_h = scaled(g->box_h);
    g->ofs_x = scaled(g->ofs_x);
    g->ofs_y = scaled(g->ofs_y);
    return true;
}

static const void* large_bitmap(lv_font_glyph_dsc_t* g, lv_draw_buf_t* out) {
    lv_font_glyph_dsc_t src{};
    if (!out || !lv_font_get_glyph_dsc(base_font, &src, g->gid.index, 0) ||
        !src.box_w || !src.box_h) return nullptr;
    lv_draw_buf_t small = *out;
    small.header.w = src.box_w;
    small.header.h = src.box_h;
    small.header.stride = lv_draw_buf_width_to_stride(src.box_w, LV_COLOR_FORMAT_A8);
    auto* bitmap = static_cast<const lv_draw_buf_t*>(lv_font_get_glyph_bitmap(&src, &small));
    if (!bitmap || !bitmap->data || out->header.stride * g->box_h > out->data_size) return nullptr;
    // Expand backwards in the rasterizer's glyph buffer, never a whole page.
    for (int y = g->box_h - 1; y >= 0; --y) {
        auto* row = bitmap->data + (y * src.box_h / g->box_h) * bitmap->header.stride;
        for (int x = g->box_w - 1; x >= 0; --x)
            out->data[y * out->header.stride + x] = row[x * src.box_w / g->box_w];
    }
    return out;
}

static bool s_sd_font_failed;
extern "C" bool mos_reader_sd_font_failed(void) { return s_sd_font_failed; }

extern "C" bool mos_reader_open(const char* path, int font_size) {
    s_sd_font_failed = false;
    if (!mos_reader_init() && !s_typeface && s_noto_id < 0 && !s_vector_path[0]) {
        mos_reading_context_clear();
        return false;
    }
    if (!path || !path[0]) {
        mos_reading_context_clear();
        SetError("No book selected");
        return false;
    }
    mos_reader_close();
    SdAccessSetMounted(mos_hal_sd_ready());

    const BookFormat format = DetectFormatByPath(path);
    if (format == BookFormat::kUnknown) {
        SetError("Unsupported format (TXT, EPUB, EBOOK)");
        return false;
    }
    int selected_size = font_size;
    NotoFont noto(nullptr, heap_caps_free);
    if (s_noto_id >= 0) {
        noto.reset(reader_noto_open(s_noto_id, font_size, mos_reader_font(font_size <= 25 ? 25 : 30)));
        if (!noto) { s_sd_font_failed = true; SetError("Could not load Noto font"); return false; }
    }
    VectorFont vector(nullptr, TtfRuntimeClose);
    if (s_vector_path[0]) {
        vector.reset(TtfRuntimeOpen(s_vector_path, font_size));
        if (!vector) {
            s_sd_font_failed = true;
            SetError("Cannot open SD font");
            return false;
        }
        s_vector_view = *TtfRuntimeFont(vector.get());
        s_vector_view.fallback = mos_reader_font(font_size <= 25 ? 25 : 30);
    }
    const lv_font_t* font = vector ? &s_vector_view : noto ? noto.get() :
        s_typeface ? s_typeface : PickFont(font_size, &selected_size);
    if (!font) {
        SetError("No reader font available");
        return false;
    }

    if (font_size > 36 && font_size <= 64 && (s_typeface || selected_size == 36)) {
        base_font = font;
        scale_px = font_size;
        enlarged.get_glyph_dsc = large_metrics;
        enlarged.get_glyph_bitmap = large_bitmap;
        enlarged.line_height = scaled(font->line_height);
        enlarged.base_line = scaled(font->base_line);
        font = &enlarged;
        selected_size = font_size;
    }

    BookInfo info;
    info.path = path;
    info.format = format;
    info.title = TitleFromPath(path);
    struct stat st{};
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        info.file_size = static_cast<size_t>(st.st_size);
        info.mtime = st.st_mtime;
    }

    auto session = std::unique_ptr<BookSession>(new (std::nothrow) BookSession());
    if (!session) {
        SetError("Out of memory");
        return false;
    }
    session->SetFont(font);
    session->SetViewport(s_view_w, s_view_h);
    session->SetLineSpacing(kReaderLineSpacingPercentDefault, kReaderParaGapDefault);
    TextStyle style{};
    // Hyphenation belongs to line breaking. Leave any remaining space at
    // the right margin instead of spreading it across the glyphs.
    style.justify = false;
    style.inline_images = false; // Text raster needs placeholders for illustrations.
    session->SetTextStyle(style);
    const OpenOutcome open_outcome = OpenSessionReservedStack(session.get(), info);
    if (open_outcome != OpenOutcome::kOk) {
        if (open_outcome == OpenOutcome::kResource) {
            SetError("Not enough memory to open the book");
            return false;
        }
        const BookReadError e = session->Error();
        switch (e) {
            case BookReadError::kNoMemory: SetError("Out of memory opening the book"); break;
            case BookReadError::kFileIo: SetError("Cannot read the book file"); break;
            case BookReadError::kUnsupported: SetError("Unsupported book format"); break;
            case BookReadError::kCacheIo: SetError("Cannot use the book cache"); break;
            default: SetError("The book could not be opened"); break;
        }
        ESP_LOGE(TAG, "open failed path=%s err=%d", path, static_cast<int>(e));
        return false;
    }

    s_session = std::move(session);
    s_noto = std::move(noto);
    s_vector = std::move(vector);
    s_font = font;
    s_font_size = selected_size;
    s_title = s_session->Title();
    s_author = s_session->Author();
    s_error.clear();
    s_raster.Reset();
    s_identity_valid = false;
    memset(&s_identity, 0, sizeof(s_identity));
    if (mos_reading_identity_ensure(path, &s_identity) && s_identity.has_id) {
        s_identity_valid = true;
    }
    // Open already prepared a page at the saved source anchor. NextPage
    // paginates on demand. Full relayout scans the entire book on the UI task.
    if (!RenderCurrent()) {
        SetError("Cannot render this page");
        mos_reader_close();
        return false;
    }
    s_session->StartReadingClock();
    LayoutReset();
    PublishCard();
    PublishReadingContext();
    ESP_LOGI(TAG, "open ok title=%s font=%d line_h=%u A=%u a=%u viewport=%dx%d",
             s_title.c_str(), s_font_size, static_cast<unsigned>(font->line_height),
             static_cast<unsigned>(lv_font_get_glyph_width(font, 'A', 0)),
             static_cast<unsigned>(lv_font_get_glyph_width(font, 'a', 0)), s_view_w, s_view_h);
    return true;
}

extern "C" void mos_reader_close(void) {
    if (s_session && !LayoutStop()) {
        // Never free a session the layout task still reads; leak it instead.
        ESP_LOGE(TAG, "layout task did not stop; leaking the session");
        s_session.release();
        s_noto.release();
        s_vector.release();
    }
    if (s_session) {
        s_session->StopReadingClock();
        s_session->Close();
        s_session.reset();
    }
    if (s_noto || s_vector) {
        s_vector.reset();
        s_font = s_inited ? PickFont(30, &s_font_size) : nullptr;
        s_noto.reset();
    }
    s_raster.Reset();
    s_title.clear();
    s_author.clear();
    s_identity_valid = false;
    memset(&s_identity, 0, sizeof(s_identity));
    mos_reading_context_clear();
}

extern "C" bool mos_reader_is_open(void) {
    return s_session && s_session->IsOpen();
}

extern "C" const char* mos_reader_title(void) {
    return s_session ? s_session->Title().c_str() : s_title.c_str();
}

extern "C" const char* mos_reader_author(void) {
    return s_session ? s_session->Author().c_str() : s_author.c_str();
}

extern "C" const char* mos_reader_chapter_title(void) {
    static std::string s_chapter;
    if (!s_session || !s_session->IsOpen()) return "";
    s_chapter = s_session->CurrentTocTitle();
    return s_chapter.c_str();
}

extern "C" const char* mos_reader_error(void) {
    return s_error.c_str();
}

extern "C" int mos_reader_progress_x10(void) {
    if (!s_session || !s_session->IsOpen()) return -1;
    // Without a global index the vendor percentage stays frozen at open.
    if (s_session->Info().format == BookFormat::kEpub) {
        if (!s_session->HasNextPage()) return 1000;
        return 1000 * s_session->ChapterIndex() / std::max(1, s_session->ChapterCount());
    }
    return s_session->ReadingProgressX10();
}

extern "C" int mos_reader_chapter_index(void) {
    if (!s_session || !s_session->IsOpen()) return 0;
    return s_session->ChapterIndex();
}
extern "C" int mos_reader_current_page(void) {
    if (!s_session || !s_session->IsOpen() || s_session->LiveRelayoutPending()) return -1;
    return s_session->CurrentPage() + 1;
}

extern "C" int mos_reader_chapter_count(void) {
    if (!s_session || !s_session->IsOpen()) return 0;
    return s_session->ChapterCount();
}

extern "C" bool mos_reader_render(void) {
    return RenderCurrent();
}

extern "C" bool mos_reader_page(mos_reader_page_t* out) {
    if (!out) return false;
    if (s_raster.empty() && !RenderCurrent()) {
        out->pixels = nullptr;
        out->width = 0;
        out->height = 0;
        return false;
    }
    out->pixels = s_raster.pixels.data();
    out->width = s_raster.width;
    out->height = s_raster.height;
    return !s_raster.empty();
}

static bool Turn(bool next) {
    if (!s_session || !s_session->IsOpen()) return false;
    const bool moved = next ? s_session->NextPage() : s_session->PrevPage();
    if (!moved) return false;
    LayoutMoved();
    RenderCurrent();
    PublishCard();
    PublishReadingContext();
    return true;
}

extern "C" bool mos_reader_next_page(void) { return Turn(true); }
extern "C" bool mos_reader_prev_page(void) { return Turn(false); }

extern "C" bool mos_reader_has_next(void) {
    return s_session && s_session->IsOpen() && s_session->HasNextPage();
}

extern "C" bool mos_reader_has_prev(void) {
    return s_session && s_session->IsOpen() && s_session->HasPrevPage();
}

extern "C" bool mos_reader_save_progress(void) {
    if (!s_session || !s_session->IsOpen()) return false;
    PublishCard();
    PublishReadingContext();
    return s_session->SaveProgress();
}

extern "C" void mos_reader_publish_card(void) {
    PublishCard();
    PublishReadingContext();
}

// ---------------------------------------------------------------- scanning --

static void ScanDir(const std::string& dir, std::vector<mos_reader_book_t>& out, int max,
                    int depth) {
    if (depth > 8 || static_cast<int>(out.size()) >= max) return;
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    while (struct dirent* ent = readdir(d)) {
        if (static_cast<int>(out.size()) >= max) break;
        if (ent->d_name[0] == '.') continue;
        const std::string path = dir + "/" + ent->d_name;
        struct stat st{};
        if (stat(path.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            // Peer readers put loose EPUBs at the card root. Never recurse
            // from there into app data, firmware, caches, or private notes.
            if (dir == "/sdcard") continue;
            if (std::strcmp(ent->d_name, "apps") == 0 || std::strcmp(ent->d_name, "temp") == 0 ||
                std::strcmp(ent->d_name, "settings") == 0 || std::strcmp(ent->d_name, "fonts") == 0 ||
                std::strcmp(ent->d_name, "fonts_ttf") == 0 || std::strcmp(ent->d_name, "fonts_ime") == 0 ||
                std::strcmp(ent->d_name, "wallpaper") == 0) {
                continue;
            }
            ScanDir(path, out, max, depth + 1);
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;
        if (std::strcmp(ent->d_name, "Read_Before_Upload.txt") == 0 ||
            std::strcmp(ent->d_name, "文件上传前必读说明.txt") == 0) {
            continue;
        }
        const BookFormat format = DetectFormatByPath(path.c_str());
        if (format == BookFormat::kUnknown || (dir == "/sdcard" && format != BookFormat::kEpub)) continue;
        mos_reader_book_t book{};
        if (path.size() >= sizeof(book.path)) continue;
        std::snprintf(book.path, sizeof(book.path), "%s", path.c_str());
        const std::string title = TitleFromPath(path.c_str());
        std::snprintf(book.title, sizeof(book.title), "%s", title.c_str());
        book.author[0] = '\0';
        out.push_back(book);
    }
    closedir(d);
}

extern "C" int mos_reader_scan(const char* root, mos_reader_book_t* out, int max) {
    if (!out || max <= 0) return 0;
    std::vector<mos_reader_book_t> found;
    found.reserve(static_cast<size_t>(max));
    if (root && root[0]) {
        ScanDir(root, found, max, 0);
    }
    std::sort(found.begin(), found.end(),
              [](const mos_reader_book_t& a, const mos_reader_book_t& b) {
                  return std::strcmp(a.title, b.title) < 0;
              });
    const int n = std::min<int>(max, static_cast<int>(found.size()));
    for (int i = 0; i < n; ++i) out[i] = found[static_cast<size_t>(i)];
    return n;
}

// ------------------------------------------------ P2-04a selection + seek --

// Build one rendered line's glyph hit boxes with the exact same spacing
// (shrink/justify), indent/centering and glyph positions as RasterPageTextToL8.
static bool BuildLineGlyphs(const lv_font_t* font, const std::string& line, int text_x,
                            int line_y, int available, bool justify, int letter_gap,
                            std::vector<mos_reader_selection_glyph_t>& out) {
    out.clear();
    if (!font || line.empty() || available <= 0) return line.empty();
    const auto spacing = MakeTextLineSpacing(font, line, available, justify, false, letter_gap);
    TextSpacingState state;
    int pen_x = text_x;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(line.data());
    size_t left = line.size();
    size_t byte_pos = 0;
    while (left > 0) {
        uint32_t cp = 0;
        const size_t n = Utf8Next(p, left, &cp);
        if (n == 0 || n > left) break;
        const size_t cp_start = byte_pos;
        p += n;
        left -= n;
        byte_pos += n;
        if (cp == '\n' || cp == '\r') continue;
        if (out.size() >= MOS_READER_SELECTION_MAX_GLYPHS) return false;
        lv_font_glyph_dsc_t gdsc{};
        const bool known = lv_font_get_glyph_dsc(font, &gdsc, cp, 0);
        mos_reader_selection_glyph_t g{};
        g.codepoint = cp;
        g.byte_start = static_cast<uint32_t>(cp_start);
        g.byte_end = static_cast<uint32_t>(byte_pos);
        g.missing = !known;
        int advance = 1;
        if (!known) {
            ObserveTextGlyph(state, font, cp, gdsc, false, letter_gap);
            advance = TextAdvanceWithGap(
                std::max(1, static_cast<int>(lv_font_get_glyph_width(font, cp, 0))), letter_gap);
            g.x = pen_x;
            g.y = line_y;
            g.w = std::max(1, advance);
            g.h = std::max(1, static_cast<int>(font->line_height));
            pen_x += advance;
        } else {
            ObserveTextGlyph(state, font, cp, gdsc, true, letter_gap);
            const int shift = spacing.Offset(state.slots, state.capacity);
            advance = TextAdvanceWithGap(TextGlyphAdvance(gdsc), letter_gap);
            const int left_over = std::min(0, static_cast<int>(gdsc.ofs_x));
            const int right = std::max(static_cast<int>(gdsc.ofs_x) + gdsc.box_w, advance);
            g.x = pen_x + shift + left_over;
            g.y = line_y;
            g.w = std::max(1, right - left_over);
            g.h = std::max(1, static_cast<int>(font->line_height));
            pen_x += advance;
        }
        out.push_back(g);
    }
    return !out.empty();
}

static bool RectForWordSpan(const std::vector<mos_reader_selection_glyph_t>& glyphs,
                            size_t span_start, size_t span_end,
                            mos_reader_selection_rect_t* out) {
    if (!out || span_end <= span_start || glyphs.empty()) return false;
    bool found = false;
    int32_t min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    for (const auto& g : glyphs) {
        if (g.byte_end <= span_start || g.byte_start >= span_end) continue;
        if (g.w <= 0 || g.h <= 0) continue;
        if (!found) {
            min_x = g.x;
            min_y = g.y;
            max_x = g.x + g.w;
            max_y = g.y + g.h;
            found = true;
        } else {
            if (g.x < min_x) min_x = g.x;
            if (g.y < min_y) min_y = g.y;
            if (g.x + g.w > max_x) max_x = g.x + g.w;
            if (g.y + g.h > max_y) max_y = g.y + g.h;
        }
    }
    if (!found || max_x <= min_x || max_y <= min_y) return false;
    out->x = min_x;
    out->y = min_y;
    out->w = max_x - min_x;
    out->h = max_y - min_y;
    return true;
}

struct ItemPlacement {
    int line_y = 0;
    int text_x = 0;
    int available = 0;
    bool justify = false;
    bool hyphenated = false;
};

static bool ComputeItemPlacement(const Page& page, size_t target_index, const lv_font_t* font,
                                 int spacing_percent, int para_gap, int page_w, int page_h,
                                 const TextStyle& style,
                                 std::vector<mos_reader_selection_glyph_t>& glyphs,
                                 ItemPlacement* out) {
    if (!font || !out || target_index >= page.items.size()) return false;
    const auto layout = MakeTextLineLayout(font, page_h, spacing_percent, false, style.line_gap);
    if (layout.count <= 0) return false;
    const int indent_px = ParaIndentPadPx(font, style.indent_chars);
    int y = 0;
    int row = 0;
    bool any = false, previous_title = false;
    try {
        for (size_t index = 0; index < page.items.size(); ++index) {
            const auto& item = page.items[index];
            if (item.kind != ContentKind::kText) {
                y += item.image_h;
                previous_title = false;
                any = true;
                continue;
            }
            if (item.text.empty()) continue;
            if (item.para_gap_before && any) {
                y += ReaderParagraphGap(para_gap, previous_title);
            }
            if (row >= layout.count || y + layout.CellHeight(row) > page_h) return false;
            if (item.chapter_title && item.text.find('\n') != std::string::npos) {
                size_t begin = 0;
                while (begin <= item.text.size()) {
                    const size_t nl = item.text.find('\n', begin);
                    if (row >= layout.count || y + layout.CellHeight(row) > page_h) return false;
                    if (index == target_index) return false; /* titles never join */
                    y += layout.CellHeight(row++);
                    if (nl == std::string::npos) break;
                    begin = nl + 1;
                }
                any = true;
                previous_title = true;
                continue;
            }
            const int available =
                page_w - ((item.para_indent && !item.chapter_title) ? indent_px : 0);
            const bool justify =
                style.justify && item.justify && !item.chapter_title;
            const auto spacing = MakeTextLineSpacing(font, item.text, available, justify, false,
                                                     style.letter_gap);
            int text_x = 0;
            if (item.chapter_title || item.centered) {
                text_x = spacing.width < page_w ? (page_w - spacing.width) / 2 : 0;
            } else if (item.para_indent) {
                text_x = indent_px;
            }
            const int line_y = y + layout.TextOffset(row);
            if (index == target_index) {
                if (item.chapter_title || item.centered) return false;
                if (!BuildLineGlyphs(font, item.text, text_x, line_y, available, justify,
                                     style.letter_gap, glyphs)) {
                    return false;
                }
                out->line_y = line_y;
                out->text_x = text_x;
                out->available = available;
                out->justify = justify;
                out->hyphenated = item.hyphenated;
                return true;
            }
            y += layout.CellHeight(row++);
            previous_title = item.chapter_title;
            any = true;
        }
    } catch (...) {
        return false;
    }
    return false;
}

static bool FinishSelection(const Page& page, size_t item_index, const std::string& line,
                            bool hyphenated, bool allow_join,
                            const std::vector<mos_reader_selection_glyph_t>& hit_glyphs,
                            int x, int y, const lv_font_t* font, int spacing_percent,
                            int para_gap, int page_w, int page_h, const TextStyle& style,
                            mos_reader_selection_t* out) {
    if (!out || item_index >= page.items.size() || hit_glyphs.empty()) return false;
    size_t byte_offset = 0;
    bool found_glyph = false;
    for (const auto& g : hit_glyphs) {
        if (g.w <= 0 || g.h <= 0) continue;
        if (x >= g.x && x < g.x + g.w && y >= g.y && y < g.y + g.h) {
            byte_offset = g.byte_start;
            found_glyph = true;
            break;
        }
    }
    if (!found_glyph) return false;
    size_t word_start = 0, word_end = 0;
    if (!mos_reader_selection_word_span(line.c_str(), line.size(), hyphenated, byte_offset,
                                        &word_start, &word_end)) {
        return false;
    }
    mos_reader_selection_t basic;
    if (!mos_reader_selection_from_glyphs(hit_glyphs.data(), hit_glyphs.size(), line.c_str(),
                                          line.size(), hyphenated, x, y, &basic)) {
        return false;
    }
    const PageItem& page_item = page.items[item_index];
    if (!allow_join || line.size() != page_item.text.size() || line != page_item.text) {
        *out = basic;
        out->incomplete = false;
        return true;
    }

    std::vector<mos_reader_selection_item_t> items(page.items.size());
    memset(items.data(), 0, items.size() * sizeof(items[0]));
    for (size_t i = 0; i < page.items.size(); ++i) {
        const PageItem& item = page.items[i];
        items[i].text = item.text.c_str();
        items[i].len = item.text.size();
        items[i].hyphenated = item.hyphenated;
        items[i].text_kind = item.kind == ContentKind::kText;
        items[i].chapter_title = item.chapter_title;
        items[i].centered = item.centered;
        items[i].para_indent = item.para_indent;
        items[i].para_gap_before = item.para_gap_before;
        items[i].source_chapter = item.source_chapter;
        items[i].source_block = item.source_block;
        items[i].source_begin = item.source_begin;
        items[i].source_end = item.source_end;
    }
    mos_reader_selection_chain_t chain;
    if (!mos_reader_selection_join_chain(items.data(), items.size(), item_index,
                                         word_start, word_end, &chain)) {
        *out = basic;
        out->incomplete = true;
        return true;
    }
    mos_reader_selection_t joined;
    memset(&joined, 0, sizeof(joined));
    snprintf(joined.word, sizeof(joined.word), "%s", chain.word);
    joined.truncated = chain.truncated;
    joined.incomplete = chain.incomplete;
    for (size_t f = 0; f < chain.fragment_count; ++f) {
        const mos_reader_selection_fragment_t& frag = chain.fragments[f];
        if (frag.item_index >= page.items.size()) {
            joined.incomplete = true;
            continue;
        }
        std::vector<mos_reader_selection_glyph_t> local_glyphs;
        const std::vector<mos_reader_selection_glyph_t>* glyphs_ptr = &hit_glyphs;
        if (frag.item_index != item_index) {
            ItemPlacement placement;
            if (!ComputeItemPlacement(page, frag.item_index, font, spacing_percent, para_gap,
                                      page_w, page_h, style, local_glyphs, &placement)) {
                joined.incomplete = true;
                continue;
            }
            glyphs_ptr = &local_glyphs;
        }
        mos_reader_selection_rect_t rect{};
        if (!RectForWordSpan(*glyphs_ptr, frag.span_start, frag.span_end, &rect)) {
            joined.incomplete = true;
            continue;
        }
        if (joined.rect_count < MOS_READER_SELECTION_MAX_RECTS) {
            joined.rects[joined.rect_count++] = rect;
        } else {
            joined.incomplete = true;
        }
    }
    if (joined.rect_count == 0) {
        *out = basic;
        out->incomplete = true;
        return true;
    }
    *out = joined;
    return true;
}

extern "C" bool mos_reader_select_word_at(int x, int y, mos_reader_selection_t* out) {
    if (!out || !s_session || !s_session->IsOpen() || !s_font) return false;
    const Page* page = nullptr;
    try {
        page = s_session->CurrentPageData();
    } catch (...) {
        page = nullptr;
    }
    if (!page || page->items.empty()) return false;
    if (x < 0 || y < 0 || x >= s_view_w || y >= s_view_h) return false;
    const TextStyle& style = s_session->Style();
    const int spacing_percent = s_session->LineSpacingPercent();
    const auto layout = MakeTextLineLayout(s_font, s_view_h, spacing_percent, false, style.line_gap);
    if (layout.count <= 0) return false;
    const int indent_px = ParaIndentPadPx(s_font, style.indent_chars);
    int y_cursor = 0;
    int row = 0;
    bool any = false, previous_title = false;
    std::vector<mos_reader_selection_glyph_t> glyphs;
    try {
        for (size_t item_index = 0; item_index < page->items.size(); ++item_index) {
            const auto& item = page->items[item_index];
            if (item.kind != ContentKind::kText) {
                if (item.image_h > 0 && y >= y_cursor && y < y_cursor + item.image_h) return false;
                y_cursor += item.image_h;
                previous_title = false;
                any = true;
                continue;
            }
            if (item.text.empty()) continue;
            if (item.para_gap_before && any) {
                y_cursor += ReaderParagraphGap(s_session->ParaGap(), previous_title);
            }
            if (row >= layout.count || y_cursor + layout.CellHeight(row) > s_view_h) return false;
            if (item.chapter_title && item.text.find('\n') != std::string::npos) {
                size_t begin = 0;
                while (begin <= item.text.size()) {
                    const size_t nl = item.text.find('\n', begin);
                    const std::string line =
                        item.text.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
                    const auto spacing = MakeTextLineSpacing(s_font, line, s_view_w, false, false,
                                                             style.letter_gap);
                    const int text_x = spacing.width < s_view_w ? (s_view_w - spacing.width) / 2 : 0;
                    if (row >= layout.count || y_cursor + layout.CellHeight(row) > s_view_h) return false;
                    const int line_y = y_cursor + layout.TextOffset(row);
                    if (!BuildLineGlyphs(s_font, line, text_x, line_y, s_view_w, false,
                                         style.letter_gap, glyphs)) {
                        if (!line.empty()) return false;
                    } else if (y >= line_y && y < line_y + s_font->line_height) {
                        if (FinishSelection(*page, item_index, line, false, false, glyphs, x, y,
                                            s_font, spacing_percent, s_session->ParaGap(),
                                            s_view_w, s_view_h, style, out)) {
                            out->chapter_index = s_session->ChapterIndex();
                            out->page = s_session->CurrentPage() + 1;
                            return true;
                        }
                    }
                    y_cursor += layout.CellHeight(row++);
                    if (nl == std::string::npos) break;
                    begin = nl + 1;
                }
                any = true;
                previous_title = true;
                continue;
            }
            const int available =
                s_view_w - ((item.para_indent && !item.chapter_title) ? indent_px : 0);
            const auto spacing = MakeTextLineSpacing(
                s_font, item.text, available,
                style.justify && item.justify && !item.chapter_title, false, style.letter_gap);
            int text_x = 0;
            if (item.chapter_title || item.centered) {
                text_x = spacing.width < s_view_w ? (s_view_w - spacing.width) / 2 : 0;
            } else if (item.para_indent) {
                text_x = indent_px;
            }
            const int line_y = y_cursor + layout.TextOffset(row);
            if (!BuildLineGlyphs(s_font, item.text, text_x, line_y, available,
                                 style.justify && item.justify && !item.chapter_title,
                                 style.letter_gap, glyphs)) {
                if (!item.text.empty()) return false;
            } else if (y >= line_y && y < line_y + s_font->line_height) {
                const bool allow_join = !item.chapter_title && !item.centered;
                if (FinishSelection(*page, item_index, item.text, item.hyphenated, allow_join,
                                    glyphs, x, y, s_font, spacing_percent, s_session->ParaGap(),
                                    s_view_w, s_view_h, style, out)) {
                    out->chapter_index = s_session->ChapterIndex();
                    out->page = s_session->CurrentPage() + 1;
                    return true;
                }
            }
            y_cursor += layout.CellHeight(row++);
            previous_title = item.chapter_title;
            any = true;
        }
    } catch (...) {
        return false;
    }
    return false;
}

// ---- Passage selection (long press + drag, Kindle style) ----
// Every rendered text line on the current page, with its glyph boxes, laid out
// exactly like mos_reader_select_word_at (and the rasterizer) does.
struct PageLine {
    size_t item_index = 0;
    std::string text;
    bool hyphenated = false;
    int line_y = 0;
    std::vector<mos_reader_selection_glyph_t> glyphs;
};

static bool CollectPageLines(std::vector<PageLine>& lines) {
    lines.clear();
    if (!s_session || !s_session->IsOpen() || !s_font) return false;
    const Page* page = nullptr;
    try {
        page = s_session->CurrentPageData();
    } catch (...) {
        page = nullptr;
    }
    if (!page || page->items.empty()) return false;
    const TextStyle& style = s_session->Style();
    const int spacing_percent = s_session->LineSpacingPercent();
    const auto layout = MakeTextLineLayout(s_font, s_view_h, spacing_percent, false, style.line_gap);
    if (layout.count <= 0) return false;
    const int indent_px = ParaIndentPadPx(s_font, style.indent_chars);
    int y_cursor = 0;
    int row = 0;
    bool any = false, previous_title = false;
    try {
        for (size_t item_index = 0; item_index < page->items.size(); ++item_index) {
            const auto& item = page->items[item_index];
            if (item.kind != ContentKind::kText) {
                y_cursor += item.image_h;
                previous_title = false;
                any = true;
                continue;
            }
            if (item.text.empty()) continue;
            if (item.para_gap_before && any) {
                y_cursor += ReaderParagraphGap(s_session->ParaGap(), previous_title);
            }
            if (row >= layout.count || y_cursor + layout.CellHeight(row) > s_view_h) break;
            if (item.chapter_title && item.text.find('\n') != std::string::npos) {
                size_t begin = 0;
                while (begin <= item.text.size()) {
                    const size_t nl = item.text.find('\n', begin);
                    PageLine pl;
                    pl.item_index = item_index;
                    pl.text = item.text.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
                    const auto spacing = MakeTextLineSpacing(s_font, pl.text, s_view_w, false, false,
                                                             style.letter_gap);
                    const int text_x = spacing.width < s_view_w ? (s_view_w - spacing.width) / 2 : 0;
                    if (row >= layout.count || y_cursor + layout.CellHeight(row) > s_view_h) return !lines.empty();
                    pl.line_y = y_cursor + layout.TextOffset(row);
                    if (!pl.text.empty() &&
                        BuildLineGlyphs(s_font, pl.text, text_x, pl.line_y, s_view_w, false,
                                        style.letter_gap, pl.glyphs)) {
                        lines.push_back(std::move(pl));
                    }
                    y_cursor += layout.CellHeight(row++);
                    if (nl == std::string::npos) break;
                    begin = nl + 1;
                }
                any = true;
                previous_title = true;
                continue;
            }
            const int available =
                s_view_w - ((item.para_indent && !item.chapter_title) ? indent_px : 0);
            const bool justify = style.justify && item.justify && !item.chapter_title;
            const auto spacing = MakeTextLineSpacing(s_font, item.text, available, justify, false,
                                                     style.letter_gap);
            int text_x = 0;
            if (item.chapter_title || item.centered) {
                text_x = spacing.width < s_view_w ? (s_view_w - spacing.width) / 2 : 0;
            } else if (item.para_indent) {
                text_x = indent_px;
            }
            PageLine pl;
            pl.item_index = item_index;
            pl.text = item.text;
            pl.hyphenated = item.hyphenated;
            pl.line_y = y_cursor + layout.TextOffset(row);
            if (BuildLineGlyphs(s_font, item.text, text_x, pl.line_y, available, justify,
                                style.letter_gap, pl.glyphs)) {
                lines.push_back(std::move(pl));
            }
            y_cursor += layout.CellHeight(row++);
            previous_title = item.chapter_title;
            any = true;
        }
    } catch (...) {
        return false;
    }
    return !lines.empty();
}

static bool WordAtGlyph(const PageLine& line, const mos_reader_selection_glyph_t& g, uint32_t* start,
                        uint32_t* end) {
    size_t s = 0, e = 0;
    if (!mos_reader_selection_word_span(line.text.c_str(), line.text.size(), line.hyphenated,
                                        g.byte_start, &s, &e) || e <= s) {
        return false;
    }
    *start = static_cast<uint32_t>(s);
    *end = static_cast<uint32_t>(e);
    return true;
}

extern "C" bool mos_reader_word_pos_at(int x, int y, bool nearest, mos_reader_text_pos_t* out) {
    if (!out) return false;
    std::vector<PageLine> lines;
    if (!CollectPageLines(lines)) return false;
    const int lh = s_font->line_height;
    int best_line = -1;
    int best_dy = INT_MAX;
    for (size_t i = 0; i < lines.size(); ++i) {
        const int top = lines[i].line_y, bottom = top + lh;
        const int dy = y < top ? top - y : (y >= bottom ? y - bottom + 1 : 0);
        if (dy < best_dy) {
            best_dy = dy;
            best_line = static_cast<int>(i);
        }
    }
    if (best_line < 0 || (!nearest && best_dy > 0)) return false;
    const PageLine& line = lines[best_line];
    int best_dx = INT_MAX;
    bool found = false;
    for (const auto& g : line.glyphs) {
        if (g.w <= 0 || g.h <= 0) continue;
        const int dx = x < g.x ? g.x - x : (x >= g.x + g.w ? x - (g.x + g.w) + 1 : 0);
        if (dx >= best_dx || (!nearest && dx > 0)) continue;
        uint32_t s = 0, e = 0;
        if (!WordAtGlyph(line, g, &s, &e)) continue;
        best_dx = dx;
        out->line = best_line;
        out->start = s;
        out->end = e;
        found = true;
        if (dx == 0) break;
    }
    return found;
}

static bool PosBefore(const mos_reader_text_pos_t& a, const mos_reader_text_pos_t& b) {
    return a.line < b.line || (a.line == b.line && a.start < b.start);
}

static void AppendBounded(mos_reader_passage_t* out, size_t* len, const char* text, size_t n) {
    if (out->truncated) return;
    if (*len + n > MOS_READER_PASSAGE_TEXT_MAX) {
        n = MOS_READER_PASSAGE_TEXT_MAX - *len;
        while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0u) == 0x80u) --n;  // UTF-8 boundary
        out->truncated = true;
    }
    memcpy(out->text + *len, text, n);
    *len += n;
    out->text[*len] = '\0';
}

extern "C" bool mos_reader_passage(mos_reader_text_pos_t a, mos_reader_text_pos_t b,
                                   mos_reader_passage_t* out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    std::vector<PageLine> lines;
    if (!CollectPageLines(lines)) return false;
    if (PosBefore(b, a)) std::swap(a, b);
    if (a.line < 0 || b.line >= static_cast<int32_t>(lines.size())) return false;
    out->from = a;
    out->to = b;
    out->chapter_index = s_session->ChapterIndex();
    out->page = mos_reader_current_page();
    size_t len = 0;
    for (int32_t li = a.line; li <= b.line; ++li) {
        const PageLine& line = lines[li];
        size_t s = li == a.line ? a.start : 0;
        size_t e = li == b.line ? b.end : line.text.size();
        if (e > line.text.size()) e = line.text.size();
        while (s < e && line.text[s] == ' ') ++s;
        // A layout-added hyphen joins the word with the next line.
        const bool joins = line.hyphenated && li < b.line && e == line.text.size() && e > s &&
                           line.text[e - 1] == '-';
        if (joins) --e;
        while (e > s && !joins && line.text[e - 1] == ' ') --e;
        if (e <= s) continue;
        AppendBounded(out, &len, line.text.c_str() + s, e - s);
        if (li < b.line && !joins) AppendBounded(out, &len, " ", 1);
        bool have = false;
        int32_t x0 = 0, x1 = 0;
        for (const auto& g : line.glyphs) {
            if (g.byte_end <= s || g.byte_start >= e || g.w <= 0) continue;
            if (!have) {
                x0 = g.x;
                x1 = g.x + g.w;
                have = true;
            } else {
                x0 = std::min<int32_t>(x0, g.x);
                x1 = std::max<int32_t>(x1, g.x + g.w);
            }
        }
        if (have && out->line_count < MOS_READER_PASSAGE_MAX_LINES) {
            mos_reader_selection_rect_t& r = out->lines[out->line_count++];
            r.x = x0;
            r.y = line.line_y;
            r.w = x1 - x0;
            r.h = s_font->line_height;
        }
    }
    while (len > 0 && out->text[len - 1] == ' ') out->text[--len] = '\0';
    return len > 0 && out->line_count > 0;
}

extern "C" int mos_reader_toc_count(void) {
    if (!s_session || !s_session->IsOpen()) return 0;
    return s_session->TocCount();
}

extern "C" int mos_reader_toc_index(void) {
    if (!s_session || !s_session->IsOpen()) return -1;
    return s_session->CurrentTocIndex();
}

extern "C" const char* mos_reader_toc_title(int index) {
    static std::string s_toc_title;
    s_toc_title.clear();
    if (!s_session || !s_session->IsOpen()) return "";
    if (const TocEntry* e = s_session->TocAt(index)) s_toc_title = e->title;
    return s_toc_title.c_str();
}

extern "C" int mos_reader_toc_depth(int index) {
    if (!s_session || !s_session->IsOpen()) return 0;
    const TocEntry* e = s_session->TocAt(index);
    return e ? e->depth : 0;
}

static bool RenderCursorPage(const BookSession* cursor, RasterImage& out) {
    if (!cursor || !s_font) return false;
    const Page* page = cursor->CurrentPageData();
    if (!page) return false;
    if (!RasterPageTextToL8(*page, s_font, cursor->LineSpacingPercent(), cursor->ParaGap(),
                            s_view_w, s_view_h, 0, out, false, nullptr, cursor->Style(), nullptr) ||
        out.empty()) {
        return false;
    }
    return true;
}

static mos_reader_seek_status_t CommitCursor(std::unique_ptr<BookSession>& cursor) {
    if (!cursor || !s_session || !s_session->IsOpen()) return MOS_READER_SEEK_ERROR;
    if (!cursor->CurrentPageData()) return MOS_READER_SEEK_ERROR;
    RasterImage raster;
    if (!RenderCursorPage(cursor.get(), raster)) return MOS_READER_SEEK_ERROR;
    if (!s_session->CommitNavigation(*cursor)) return MOS_READER_SEEK_ERROR;
    LayoutMoved();
    s_raster = std::move(raster);
    PublishCard();
    PublishReadingContext();
    return MOS_READER_SEEK_OK;
}

static mos_reader_seek_status_t MakeProgressCursor(int progress, int target_chapter,
                                                   std::unique_ptr<BookSession>& out) {
    int value = 0;
    auto cursor = s_session->CreateNavigationCursor(BookSession::NavigationKind::kProgress, value);
    if (!cursor) return MOS_READER_SEEK_ERROR;
    if (!cursor->PrepareNavigation(BookSession::NavigationKind::kProgress, progress)) {
        return MOS_READER_SEEK_ERROR;
    }
    if (!cursor->CurrentPageData()) return MOS_READER_SEEK_ERROR;
    if (target_chapter >= 0 && cursor->ChapterIndex() != target_chapter) {
        return MOS_READER_SEEK_OUT_OF_RANGE;
    }
    out = std::move(cursor);
    return MOS_READER_SEEK_OK;
}

// Create an unwritten navigation cursor positioned at the first page of a
// reading chapter, using preview source anchors while structure is pending and
// bounded progress navigation once full chapters are available.
static mos_reader_seek_status_t ChapterStartCursor(int target_chapter,
                                                   std::unique_ptr<BookSession>& out) {
    if (!s_session || !s_session->IsOpen()) return MOS_READER_SEEK_ERROR;
    const BookFormat fmt = s_session->Info().format;
    if (fmt == BookFormat::kTxt) {
        if (target_chapter != 0) return MOS_READER_SEEK_OUT_OF_RANGE;
        return MakeProgressCursor(0, 0, out);
    }
    if (s_session->StructurePending()) {
        if (fmt == BookFormat::kEbook && s_session->TocCount() > 0 &&
            target_chapter < s_session->TocCount()) {
            int value = target_chapter;
            auto cursor = s_session->CreateNavigationCursor(BookSession::NavigationKind::kToc, value);
            if (cursor && cursor->PrepareNavigation(BookSession::NavigationKind::kToc, target_chapter) &&
                cursor->CurrentPageData() && cursor->ChapterIndex() == target_chapter) {
                out = std::move(cursor);
                return MOS_READER_SEEK_OK;
            }
        }
        int value = 0;
        auto cursor = s_session->CreateNavigationCursor(BookSession::NavigationKind::kRefresh, value);
        if (!cursor) return MOS_READER_SEEK_ERROR;
        BookSession::LayoutAnchor anchor{};
        anchor.valid = true;
        anchor.txt = false;
        anchor.source_chapter = static_cast<uint32_t>(target_chapter);
        anchor.source_block = 0;
        anchor.source_offset = 0;
        anchor.source_para_start = true;
        if (!cursor->BeginLiveRelayout(&anchor)) return MOS_READER_SEEK_ERROR;
        if (!cursor->PrepareNavigation(BookSession::NavigationKind::kRefresh, 0) ||
            !cursor->CurrentPageData()) {
            return MOS_READER_SEEK_ERROR;
        }
        if (cursor->ChapterIndex() != target_chapter) return MOS_READER_SEEK_NOT_FOUND;
        out = std::move(cursor);
        return MOS_READER_SEEK_OK;
    }
    // Full reading-chapter map available: bounded binary search over progress
    // (at most 11 cursor probes), then land on the exact chapter's first page.
    int lo = 0, hi = 1000;
    int best = -1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        int value = 0;
        auto probe = s_session->CreateNavigationCursor(BookSession::NavigationKind::kProgress, value);
        if (!probe) return MOS_READER_SEEK_ERROR;
        if (!probe->PrepareNavigation(BookSession::NavigationKind::kProgress, mid) ||
            !probe->CurrentPageData()) {
            hi = mid - 1;
            continue;
        }
        const int ch = probe->ChapterIndex();
        if (ch >= target_chapter) {
            best = mid;
            hi = mid - 1;
        } else {
            lo = mid + 1;
        }
    }
    if (best < 0) return MOS_READER_SEEK_OUT_OF_RANGE;
    int final_value = 0;
    auto cursor = s_session->CreateNavigationCursor(BookSession::NavigationKind::kProgress, final_value);
    if (!cursor) return MOS_READER_SEEK_ERROR;
    if (!cursor->PrepareNavigation(BookSession::NavigationKind::kProgress, best) ||
        !cursor->CurrentPageData()) {
        return MOS_READER_SEEK_ERROR;
    }
    if (cursor->ChapterIndex() != target_chapter) return MOS_READER_SEEK_LIMIT;
    if (cursor->PageCount() > 0 && cursor->CurrentPage() != 0) {
        if (!cursor->GoToPage(0) || !cursor->CurrentPageData()) return MOS_READER_SEEK_ERROR;
    }
    out = std::move(cursor);
    return MOS_READER_SEEK_OK;
}

static int CountQuoteOnPage(const Page* page, const char* normalized_quote, bool* overflow) {
    if (overflow) *overflow = false;
    if (!page || !normalized_quote || !normalized_quote[0]) return 0;
    std::vector<char> buf(8192);
    size_t used = 0;
    buf[0] = '\0';
    bool join_next = false;
    for (const auto& item : page->items) {
        if (item.kind != ContentKind::kText || item.text.empty()) continue;
        const bool separate = used > 0 && !join_next;
        if (!mos_reader_selection_append_normalized(buf.data(), &used, buf.size(), item.text.c_str(),
                                                    item.hyphenated, separate)) {
            if (overflow) *overflow = true;
            return 0;
        }
        join_next = item.hyphenated;
    }
    return mos_reader_selection_count_matches(buf.data(), normalized_quote);
}

static mos_reader_seek_status_t AdvanceCursorPages(std::unique_ptr<BookSession>& cursor,
                                                   int target_chapter, int pages_to_advance,
                                                   bool* crossed_chapter) {
    if (crossed_chapter) *crossed_chapter = false;
    for (int i = 0; i < pages_to_advance; ++i) {
        if (cursor->ChapterIndex() != target_chapter) {
            if (crossed_chapter) *crossed_chapter = true;
            return MOS_READER_SEEK_OUT_OF_RANGE;
        }
        if (!cursor->HasNextPage() || !cursor->NextPage()) return MOS_READER_SEEK_OUT_OF_RANGE;
        if (cursor->ChapterIndex() != target_chapter) {
            if (crossed_chapter) *crossed_chapter = true;
            return MOS_READER_SEEK_OUT_OF_RANGE;
        }
        if (!cursor->CurrentPageData()) return MOS_READER_SEEK_ERROR;
    }
    return MOS_READER_SEEK_OK;
}

extern "C" mos_reader_seek_status_t mos_reader_seek(int chapter_index, int page,
                                                    const char* quote) {
    if (!s_session || !s_session->IsOpen() || !s_font) return MOS_READER_SEEK_ERROR;
    if (page != -1 && page < 1) return MOS_READER_SEEK_INVALID_ARGUMENT;
    if (!mos_reader_selection_quote_valid(quote)) return MOS_READER_SEEK_INVALID_ARGUMENT;
    char normalized[MOS_READER_SEEK_QUOTE_MAX + 2] = {0};
    const bool has_quote = quote && quote[0] != '\0';
    if (has_quote) {
        if (!mos_reader_selection_normalize_quote(quote, normalized, sizeof(normalized)) ||
            normalized[0] == '\0') {
            return MOS_READER_SEEK_INVALID_ARGUMENT;
        }
    }
    const mos_reader_seek_status_t chk =
        mos_reader_selection_validate_chapter(chapter_index, s_session->ChapterCount());
    if (chk != MOS_READER_SEEK_OK) return chk;
    const int current_chapter = s_session->ChapterIndex();
    if (chapter_index == -1 && page == -1 && !has_quote) return MOS_READER_SEEK_OK;
    const int target = chapter_index >= 0 ? chapter_index : current_chapter;
    if (target < 0 || target >= s_session->ChapterCount()) return MOS_READER_SEEK_OUT_OF_RANGE;

    std::unique_ptr<BookSession> cursor;
    mos_reader_seek_status_t st = ChapterStartCursor(target, cursor);
    if (st != MOS_READER_SEEK_OK) return st;
    const int total_pages = cursor->PageCount();

    if (!has_quote) {
        const int advance = page >= 1 ? page - 1 : 0;
        if (advance > 0) {
            if (advance > static_cast<int>(MOS_READER_SEEK_MAX_PAGES)) return MOS_READER_SEEK_LIMIT;
            if (total_pages > 0 && advance >= total_pages) return MOS_READER_SEEK_OUT_OF_RANGE;
            bool crossed = false;
            const mos_reader_seek_status_t adv =
                AdvanceCursorPages(cursor, target, advance, &crossed);
            if (adv != MOS_READER_SEEK_OK) {
                return crossed ? MOS_READER_SEEK_OUT_OF_RANGE : adv;
            }
        }
        return CommitCursor(cursor);
    }

    // Bounded scan inside the target chapter only. Count matches to reject
    // ambiguity; if capped before chapter end report LIMIT explicitly.
    int match_page = -1;
    int matches = 0;
    bool reached_end = false;
    int page_no = 0;
    for (;;) {
        const Page* pg = cursor->CurrentPageData();
        if (!pg) return MOS_READER_SEEK_ERROR;
        bool overflow = false;
        const int found = CountQuoteOnPage(pg, normalized, &overflow);
        if (overflow) return MOS_READER_SEEK_LIMIT;
        if (found > 0) {
            if (matches > 0 || found > 1) return MOS_READER_SEEK_AMBIGUOUS;
            matches = found;
            match_page = page_no;
        }
        if (page_no + 1 >= static_cast<int>(MOS_READER_SEEK_MAX_PAGES)) {
            if (cursor->HasNextPage()) return MOS_READER_SEEK_LIMIT;
            reached_end = true;
            break;
        }
        if (!cursor->HasNextPage()) {
            reached_end = true;
            break;
        }
        if (!cursor->NextPage()) {
            reached_end = true;
            break;
        }
        if (cursor->ChapterIndex() != target) {
            reached_end = true;
            break;
        }
        ++page_no;
    }
    (void)reached_end;
    if (matches == 0) return MOS_READER_SEEK_NOT_FOUND;
    if (matches > 1) return MOS_READER_SEEK_AMBIGUOUS;

    std::unique_ptr<BookSession> matched;
    st = ChapterStartCursor(target, matched);
    if (st != MOS_READER_SEEK_OK) return st;
    if (match_page > 0) {
        bool crossed = false;
        st = AdvanceCursorPages(matched, target, match_page, &crossed);
        if (st != MOS_READER_SEEK_OK) return st;
    }
    const Page* verify = matched->CurrentPageData();
    if (!verify) return MOS_READER_SEEK_ERROR;
    bool overflow = false;
    if (CountQuoteOnPage(verify, normalized, &overflow) <= 0) return MOS_READER_SEEK_NOT_FOUND;
    return CommitCursor(matched);
}

extern "C" mos_reader_seek_status_t mos_reader_seek_chapter(int chapter_index) {
    return mos_reader_seek(chapter_index, -1, nullptr);
}

extern "C" mos_reader_seek_status_t mos_reader_seek_toc(int toc_index) {
    if (!s_session || !s_session->IsOpen() || !s_font) return MOS_READER_SEEK_ERROR;
    if (toc_index < 0) return MOS_READER_SEEK_INVALID_ARGUMENT;
    if (toc_index >= s_session->TocCount()) return MOS_READER_SEEK_OUT_OF_RANGE;
    int value = toc_index;
    auto cursor = s_session->CreateNavigationCursor(BookSession::NavigationKind::kToc, value);
    if (!cursor) return MOS_READER_SEEK_ERROR;
    if (!cursor->PrepareNavigation(BookSession::NavigationKind::kToc, toc_index) ||
        !cursor->CurrentPageData()) {
        return MOS_READER_SEEK_NOT_FOUND;
    }
    if (cursor->CurrentTocIndex() != toc_index) return MOS_READER_SEEK_NOT_FOUND;
    return CommitCursor(cursor);
}
