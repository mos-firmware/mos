# Native reader: the stock CloudZao reader engine (read-only vendor sources)
# plus mOS adapters. The shell owns the screens and e-ink refresh policy.
set(VENDOR_MAIN "${CMAKE_CURRENT_LIST_DIR}/../../../vendor/main")
set(VENDOR_BOARD "${VENDOR_MAIN}/boards/metalio-e-ink4-plus")

set(READER_VENDOR_SRCS
    "${VENDOR_MAIN}/business/reader/book_bookmarks.cc"
    "${VENDOR_MAIN}/business/reader/book_disk_cache.cc"
    "${VENDOR_MAIN}/business/reader/book_home_snapshot.cc"
    "${VENDOR_MAIN}/business/reader/book_library.cc"
    "${VENDOR_MAIN}/business/reader/book_progress_cache.cc"
    "${VENDOR_MAIN}/business/reader/book_session.cc"
    "${VENDOR_MAIN}/business/reader/book_session_nav.cc"
    "${VENDOR_MAIN}/business/reader/book_session_structure_cache.cc"
    "${VENDOR_MAIN}/business/reader/ebook_document.cc"
    "${VENDOR_MAIN}/business/reader/epub_document.cc"
    "${VENDOR_MAIN}/business/reader/html_content.cc"
    "${VENDOR_MAIN}/business/reader/list_thumbnail_cache.cc"
    "${VENDOR_MAIN}/business/reader/page_text_raster.cc"
    "${VENDOR_MAIN}/business/reader/reader_page_job.cc"
    "${VENDOR_MAIN}/business/reader/text_encoding.cc"
    "${VENDOR_MAIN}/business/reader/txt_chapter.cc"
    "${VENDOR_MAIN}/business/reader/zip_image_decode.cc"
    "${VENDOR_MAIN}/business/reader/zip_reader.cc"

    "${VENDOR_MAIN}/boards/common/storage/sd_access.cc"
    "${VENDOR_MAIN}/boards/common/storage/sd_directory_page.cc"

    "${VENDOR_MAIN}/infra/diagnostics/firmware_memory.cc"
    "${VENDOR_MAIN}/infra/image/image_geometry.cc"
    "${VENDOR_MAIN}/infra/storage/file_write.cc"
    "${VENDOR_MAIN}/infra/storage/sd_file_commit.cc"
    "${VENDOR_MAIN}/infra/storage/settings.cc"
    "${VENDOR_MAIN}/infra/storage/storage_error.cc"
    "${VENDOR_MAIN}/infra/tasks/task_create.cc"

    "${VENDOR_MAIN}/sysmgmt/tasks/task_executor.cc"

    "${VENDOR_MAIN}/ui/common/drawing/font/ttf_face.cc"
    "${VENDOR_MAIN}/ui/common/drawing/font/ttf_runtime.cc"
    "${VENDOR_MAIN}/ui/common/drawing/font/epdfont.cc"
    "${VENDOR_MAIN}/ui/common/drawing/font/fontpack_lvgl.cc"
)

idf_component_register(
    # web_html_parser.c is the pure, link-aware parser/model for the built-in
    # Web (P2-11b). It sits beside the stock Reader parser; the stock
    # html_content.cc above stays compiled unchanged for EPUB/Reader.
    SRCS "reader_engine.cpp" "reader_noto.cpp" "reader_cover.cpp" "reader_selection.c" "web_html_parser.c" "reader_adapters.cpp" "sd_data_layout_adapted.cc" "font_loader_adapted.c"
         ${READER_VENDOR_SRCS}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "compat" "../../interfaces" "../../../sdk/include" "${VENDOR_MAIN}" "${VENDOR_BOARD}" "${VENDOR_MAIN}/infra/storage"
    REQUIRES lvgl mos_hal services
    PRIV_REQUIRES freertos runtime esp_timer esp_driver_gpio esp_partition nvs_flash fatfs vfs mbedtls espressif__cjson espressif__zlib espressif__freetype esp_hw_support
)

# The stock engine catches std::bad_alloc; keep exceptions available for these
# sources even though the rest of the core is built without them.
target_compile_options(${COMPONENT_LIB} PRIVATE -fexceptions -Wno-error=missing-field-initializers)

# Use the stock module set (TrueType and CFF, no SDF renderer).
if(TARGET freetype)
    target_compile_definitions(freetype PRIVATE
        FT_CONFIG_MODULES_H="${VENDOR_MAIN}/ui/common/drawing/font/freetype_modules.h")
    target_compile_options(freetype PRIVATE -Os -fjump-tables -ftree-switch-conversion)
endif()
