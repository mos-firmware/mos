cmake_minimum_required(VERSION 3.16)
project(mos_shell_preview C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# LVGL is fetched by the core build; point this at the checkout it uses.
if(NOT DEFINED MOS_LVGL_DIR)
    set(MOS_LVGL_DIR "$ENV{HOME}/mos/os/managed_components/lvgl__lvgl")
endif()
set(LV_BUILD_CONF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h" CACHE PATH "" FORCE)
set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${MOS_LVGL_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/lvgl")

# os/components/shell and its interfaces, compiled from the working tree.
set(SHELL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(CORE_DIR "${SHELL_DIR}/../..")

add_executable(preview
    host_main.c
    host_stubs.c
    host_stubs.h
    now_playing_tests.inc
    canvas_input_test.c
    fwroles_test.c
    sim_display.c
    sim_png.c
    ${SHELL_DIR}/shell_theme.c
    ${SHELL_DIR}/shell_api.c
    ${SHELL_DIR}/shell_keyboard.c
    ${SHELL_DIR}/shell_update.c
    ${SHELL_DIR}/shell_swupdate.c
    ${SHELL_DIR}/shell_ui.c
    ${SHELL_DIR}/shell_follow.c
    ${SHELL_DIR}/shell_home.c
    ${SHELL_DIR}/shell_addapp.c
    ${SHELL_DIR}/shell_firmware_items.c
    ${SHELL_DIR}/shell_icons.c
    ${SHELL_DIR}/shell_settings.c
    ${SHELL_DIR}/shell_transfer.c
    ${SHELL_DIR}/shell_wifi.c
    ${SHELL_DIR}/shell_bluetooth.c
    ${SHELL_DIR}/shell_camera.c
    ${CORE_DIR}/../services/camera/camera_image.c
    ${CORE_DIR}/../services/camera/camera_qr.c
    ${CORE_DIR}/../services/camera/third_party/quirc/lib/quirc.c
    ${CORE_DIR}/../services/camera/third_party/quirc/lib/identify.c
    ${CORE_DIR}/../services/camera/third_party/quirc/lib/decode.c
    ${CORE_DIR}/../services/camera/third_party/quirc/lib/version_db.c
    ${SHELL_DIR}/shell_side.c
    ${SHELL_DIR}/shell_power.c
    ${SHELL_DIR}/shell_web.c
    ${CORE_DIR}/components/web/mos_web.c
    ${CORE_DIR}/components/web_engine/src/engine/html_parser.c
    ${CORE_DIR}/components/web_engine/src/engine/css_parser.c
    ${CORE_DIR}/components/web_engine/src/engine/dom.c
    ${CORE_DIR}/components/web_engine/platform/platform.c
    ${CORE_DIR}/components/web_engine/mos/mos_web_site.c
    ${CORE_DIR}/components/reader/web_html_parser.c
    ${CORE_DIR}/../services/net/mos_net_url.c
    ${CORE_DIR}/../services/net/mos_net_cookie.c
    ${CORE_DIR}/../services/net/mos_net_fetch_policy.c
    ${CORE_DIR}/../services/net/mos_net_fetch_core.c
    ${SHELL_DIR}/shell_overlay.c
    ${SHELL_DIR}/shell_shade.c
    ${SHELL_DIR}/assets/mos_font_16.c
    ${SHELL_DIR}/assets/mos_font_20.c
    ${SHELL_DIR}/assets/mos_font_24.c
    ${SHELL_DIR}/assets/mos_font_28.c
    ${SHELL_DIR}/assets/mos_font_36.c
    ${SHELL_DIR}/assets/mos_icon_30.c
)
target_include_directories(preview PRIVATE
    "${MOS_LVGL_DIR}/src"
    "${SHELL_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/stub_include"
    "${CORE_DIR}/interfaces"
    "${CORE_DIR}/components/runtime"
    "${CORE_DIR}/../services/net/include"
    "${CORE_DIR}/../services/cellular/include"
    "${CORE_DIR}/../services/camera"
    "${CORE_DIR}/components/web/include"
    "${CORE_DIR}/components/web_engine/include"
    "${CORE_DIR}/components/web_engine/mos"
    "${CORE_DIR}/components/reader/include"
    "${CORE_DIR}/../sdk/include"
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
# ESP_LOGD is a no-op in the host stub, so a file whose only use of TAG is a
# debug log looks unused here (it is used in the device build).
target_compile_options(preview PRIVATE -Wall -Wextra -Wno-unused-variable)
target_link_libraries(preview PRIVATE lvgl m pthread)
target_compile_definitions(preview PRIVATE MOS_CAMERA_USER_ROOT="/tmp/mos-camera-ui")
target_compile_definitions(preview PRIVATE QUIRC_MAX_REGIONS=4096)

# Real shell intent pump + return-to-origin selftest. This target compiles the
# actual mos_shell.c and mos_intents.c against tiny host stubs (no LVGL display,
# no FreeRTOS tasks) so the shell's dispatch/ack/completion and return state
# machine run for real. It does not link lvgl; the few LVGL calls mos_shell.c
# makes are stubbed in intents_shell_test.c. Run:
#   ./intents-selftest        (exit 0 ok, 10 failure)
add_executable(intents-selftest
    intents_shell_test.c
    ${SHELL_DIR}/mos_shell.c
    ${CORE_DIR}/components/runtime/mos_intents.c
)
target_include_directories(intents-selftest PRIVATE
    "${MOS_LVGL_DIR}/src"
    "${SHELL_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/stub_include"
    "${CORE_DIR}/interfaces"
    "${CORE_DIR}/components/runtime"
    "${CORE_DIR}/../services/net/include"
    "${CORE_DIR}/../services/cellular/include"
    "${CORE_DIR}/../services/camera"
    "${CORE_DIR}/components/web/include"
    "${CORE_DIR}/components/reader/include"
    "${CORE_DIR}/../sdk/include"
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_compile_options(intents-selftest PRIVATE -Wall -Wextra -Wno-unused-variable)
target_link_libraries(intents-selftest PRIVATE m pthread)
