# Mos board layer.
#
# The parallel EPD driver is the vendor EPDiy tree, compiled in place from the
# read-only vendor reference (no copy lives in this component). Board-specific
# wiring (TPS65185 power sequencing, PCA9555 latch, pins) is implemented here.

set(MOS_EPD_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../vendor/main/boards/common/display/epdiy")
set(MOS_MAIN_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../vendor/main")

# M1 self test: draw borders + checkerboard and flush once from init.
# Enable with: idf.py -B build/w1 -DMOS_HAL_SELFTEST=1 build
option(MOS_HAL_SELFTEST "Draw and flush a panel self-test pattern at init" OFF)

# Files owned by W1; these build with -Wall -Wextra. The vendor EPDiy sources
# are compiled as-is (their warnings are not ours to fix).
set(MOS_HAL_OWN_SRCS
    "mos_fb_convert.c"
    "mos_hal.c"
    "mos_hal_bus.c"
    "mos_hal_epd.c"
    "mos_hal_ioexp.c"
    "mos_hal_keys.c"
    "mos_hal_power.c"
    "mos_hal_sd.c"
    "mos_hal_sleep.cpp"
    "mos_hal_task.c"
    "mos_hal_touch.c"
    "mos_hal_camera.cpp"
)
# Wi-Fi vs EPD interrupt diagnostics / containment (options in os/CMakeLists.txt,
# both default OFF). Not compiled at all unless one of them is ON.
if(MOS_EPD_IRQ_DIAG OR MOS_EPD_IRQ_CONTAIN)
    list(APPEND MOS_HAL_OWN_SRCS "mos_hal_irqdiag.c")
endif()

set(MOS_EPD_SRCS
    "${MOS_EPD_DIR}/epdiy.c"
    "${MOS_EPD_DIR}/render.c"
    "${MOS_EPD_DIR}/highlevel.c"
    "${MOS_EPD_DIR}/displays.c"
    "${MOS_EPD_DIR}/builtin_waveforms.c"
    "${MOS_EPD_DIR}/epdiy_riscv_ve_stub.c"
    "${MOS_EPD_DIR}/output_common/line_queue.c"
    "${MOS_EPD_DIR}/output_common/lut.c"
    "${MOS_EPD_DIR}/output_common/render_context.c"
    "${MOS_EPD_DIR}/output_common/render_method.c"
    "${MOS_EPD_DIR}/output_lcd/lcd_driver.c"
    "${MOS_EPD_DIR}/output_lcd/render_lcd.c"
    "${MOS_EPD_DIR}/panel/epd_board.c"
    "${MOS_EPD_DIR}/panel/board_specific.c"
    "${MOS_EPD_DIR}/waveforms/my_waveform.c"
    "${MOS_EPD_DIR}/waveforms/my_waveform_trim.c"
)

idf_component_register(
    SRCS
        ${MOS_HAL_OWN_SRCS}
        ${MOS_EPD_SRCS}
    INCLUDE_DIRS
        "."
        "include"
        "../../interfaces"
    PRIV_INCLUDE_DIRS
        "private"
        "${MOS_MAIN_DIR}"
        "${MOS_EPD_DIR}"
        "${MOS_EPD_DIR}/output_common"
        "${MOS_EPD_DIR}/output_lcd"
        "${MOS_EPD_DIR}/panel"
        "${MOS_EPD_DIR}/waveforms"
    REQUIRES
        esp_lcd
        esp_driver_cam
        esp_hal_lcd
        esp_hal_i2s
        esp_hal_rmt
        esp_driver_dma
        esp_driver_rmt
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_ledc
        esp_driver_sdmmc
        esp_timer
        esp_pm
        esp_mm
        fatfs
        sdmmc
        esp_psram
        esp_hw_support
        freertos
        log
)

foreach(_src ${MOS_HAL_OWN_SRCS})
    set_source_files_properties("${_src}" PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
endforeach()

# ESP32-S31 light sleep: the vendor's ESP-IDF fixes (mos_hal_sleep.cpp).
include("${MOS_MAIN_DIR}/boards/common/power/s31_sleep/s31_sleep_sdk.cmake")
set_source_files_properties("${MOS_MAIN_DIR}/boards/common/power/s31_sleep/s31_sleep.cc"
    PROPERTIES COMPILE_OPTIONS "-Wno-volatile")

if(MOS_LIGHT_SLEEP)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_LIGHT_SLEEP=1)
endif()
if(MOS_POWER_LOG)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_POWER_LOG=1)
endif()

if(MOS_HAL_SELFTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_HAL_SELFTEST=1)
    message(STATUS "mos_hal: panel self test enabled")
endif()
