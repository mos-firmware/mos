// Small glue for stock reader sources: English fallback strings the engine
// emits, plus no-op image/wallpaper hooks for the first native slice.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>

#include "infra/image/image_decode.h"
#include "infra/storage/sd_paths.h"
#include "assets/lang_config.h"
#include "assets/lang_reader.h"
#include "business/wallpaper/wallpaper_active.h"
#include "ui/common/drawing/font/ui_fonts.h"

const char* LangString_BOOK_BLANK = " ";
const char* LangString_BOOK_BOOKMARK_ADD_MEMORY = "Not enough memory for the bookmark";
const char* LangString_BOOK_BOOKMARK_BOOKMARK_FILE_IS_DAMAGED = "The bookmark file is damaged";
const char* LangString_BOOK_BOOKMARK_BOOKMARK_LIMIT_REACHED_256 = "Bookmark limit reached";
const char* LangString_BOOK_BOOKMARK_BOOKMARK_VERIFICATION_FAILED = "Bookmark verification failed";
const char* LangString_BOOK_BOOKMARK_CANNOT_READ_BOOKMARKS = "Cannot read bookmarks";
const char* LangString_BOOK_BOOKMARK_CANNOT_SAVE_BOOKMARKS_CHECK_THE_SD_CARD =
    "Cannot save bookmarks; check the SD card";
const char* LangString_BOOK_BOOKMARK_IMAGE = "[Image]";
const char* LangString_BOOK_BOOKMARK_IMAGE_SUFFIX = " [Image]";
const char* LangString_BOOK_BOOKMARK_LAYOUT_BUSY = "The book is still being laid out";
const char* LangString_BOOK_BOOKMARK_NO_MORE_BOOKMARK_IDS_AVAILABLE =
    "No bookmark ids are available";
const char* LangString_BOOK_BOOKMARK_NO_VALID_TEXT_POSITION = "No valid text position";
const char* LangString_BOOK_BOOKMARK_NOT_ENOUGH_MEMORY_TO_READ_BOOKMARKS =
    "Not enough memory to read bookmarks";
const char* LangString_BOOK_BOOKMARK_NOT_ENOUGH_MEMORY_TO_REMOVE_BOOKMARKS =
    "Not enough memory to remove bookmarks";
const char* LangString_BOOK_BOOKMARK_NOT_ENOUGH_MEMORY_TO_SAVE_BOOKMARKS =
    "Not enough memory to save bookmarks";
const char* LangString_BOOK_BOOKMARK_THE_BOOK_HAS_CHANGED_ORIGINAL_BOOKMARKS_CANNOT_BE_LOCATED =
    "The book has changed; original bookmarks cannot be located";
const char* LangString_BOOK_BOOKMARK_UNSUPPORTED_BOOKMARK_FILE =
    "Unsupported bookmark file";
const char* LangString_BOOK_CHAPTER_FMT = "Chapter %d";
const char* LangString_BOOK_CHAPTER_NO_TEXT = "(This chapter has no text)";
const char* LangString_BOOK_DELETE_FAILED = "Could not delete the book";
const char* LangString_BOOK_ILLUSTRATION = "[Illustration]";
const char* LangString_BOOK_NO_SD = "No SD card";
const char* LangString_BOOK_PAGE_FMT = "Page %d";
const char* LangString_BOOK_PATH_INVALID = "Invalid book path";
const char* LangString_COMMON_MEMORY_RETRY = "Out of memory; try again";

// The stock UI has a Chinese/English shelf label; English is enough here.
const char* LangBookHomeLabel(bool chinese) {
    (void)chinese;
    return "Library";
}

// fontpack fallback asks whether the UI font is a TTF/OTF file; it is not.
const char* UiFontFile(void) { return ""; }

// The vendor sd_layout.cc pulls in the cloud endpoint list; the reader only
// needs the directory helper, so keep this small mOS-owned version. The VFS
// mount root itself (/sdcard) already exists and some FAT backends reject
// mkdir() on it with EINVAL, so skip anything that already stats as a dir.
static bool EnsureOneDirectory(const char* path) {
    struct stat st{};
    if (stat(path, &st) == 0) return S_ISDIR(st.st_mode);
    if (mkdir(path, 0777) == 0) return true;
    return errno == EEXIST;
}

int SdEnsureDirectory(const char* path) {
    if (!path || !path[0]) return 0;
    char buf[512];
    std::snprintf(buf, sizeof(buf), "%s", path);
    for (char* p = buf + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = '\0';
        if (!EnsureOneDirectory(buf)) return 0;
        *p = '/';
    }
    return EnsureOneDirectory(buf) ? 1 : 0;
}

// Reading-wallpaper support is optional and not part of the first slice.
bool Wallpaper_TryResolveReadingWallpaperPath(char* out_path, size_t out_len) {
    (void)out_path;
    (void)out_len;
    return false;
}

// Images/illustrations are a later milestone. Keep the page raster text-only
// and make image lookups fail cleanly.
bool DecodeImageToL8(const uint8_t*, size_t, int, int, RasterImage&, ImageDecodeCancelled,
                     void*, ImageDecodeError* error) {
    if (error) *error = ImageDecodeError::kUnsupported;
    return false;
}

bool DecodeImageFileToL8(const char*, int, int, RasterImage&, ImageDecodeCancelled, void*,
                         ImageDecodeError* error, StorageError*) {
    if (error) *error = ImageDecodeError::kUnsupported;
    return false;
}
