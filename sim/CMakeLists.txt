cmake_minimum_required(VERSION 3.16)
project(mos_sim C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT DEFINED MOS_LVGL_DIR OR MOS_LVGL_DIR STREQUAL "")
    set(MOS_LVGL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../os/managed_components/lvgl__lvgl")
endif()
if(NOT EXISTS "${MOS_LVGL_DIR}/lvgl.h")
    message(FATAL_ERROR
        "LVGL 9.5 not found at ${MOS_LVGL_DIR}.\n"
        "The firmware's managed component is used when present; otherwise pass\n"
        "  -DMOS_LVGL_DIR=/path/to/lvgl      (lvgl 9.5 checkout, tag v9.5.0)")
endif()

# Host build of LVGL with our minimal config.
set(LV_BUILD_CONF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h" CACHE PATH "" FORCE)
set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${MOS_LVGL_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/lvgl")

add_executable(mos_sim
    sim_main.c
    sim_display.c
    sim_png.c
    sim_draw.c
    sim_api.c
    sim_home.c
)

target_include_directories(mos_sim PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../sdk/include"
)

target_compile_options(mos_sim PRIVATE -Wall -Wextra)
target_link_libraries(mos_sim PRIVATE lvgl m dl pthread)
