idf_component_register(
    SRCS "src/engine/html_parser.c"
         "src/engine/css_parser.c"
         "src/engine/dom.c"
         "src/engine/layout.c"
         "src/engine/svg_parser.c"
         "src/engine/gpu_renderer.c"
         "src/engine/js_engine.c"
         "platform/platform.c"
         "mos/mos_web_site.c"
    INCLUDE_DIRS "include" "mos"
    REQUIRES esp_timer
)
target_compile_definitions(${COMPONENT_LIB} PRIVATE _GNU_SOURCE)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-misleading-indentation -Wno-error)
