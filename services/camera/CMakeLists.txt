idf_component_register(SRCS "camera_image.c" "camera_qr.c"
    "third_party/quirc/lib/quirc.c"
    "third_party/quirc/lib/identify.c"
    "third_party/quirc/lib/decode.c"
    "third_party/quirc/lib/version_db.c"
    INCLUDE_DIRS ".")
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)
# Large/dense codes exceed quirc's tiny 254-region default. The 470 has PSRAM.
target_compile_definitions(${COMPONENT_LIB} PRIVATE QUIRC_MAX_REGIONS=4096)
set_source_files_properties(
    "third_party/quirc/lib/quirc.c" "third_party/quirc/lib/identify.c"
    "third_party/quirc/lib/decode.c" "third_party/quirc/lib/version_db.c"
    PROPERTIES COMPILE_OPTIONS "-Wno-unused-parameter;-Wno-sign-compare")
