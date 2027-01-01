cmake_minimum_required(VERSION 3.16)

# mOS firmware: required OS components live in os/components/*; optional
# system services (net, cellular, audio, camera, fileshare, usbdisk) live in
# services/* and are built into the same image.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../services")
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/../vendor/main/CMakeLists.txt")
    message(FATAL_ERROR "vendor/ is empty. Run: git submodule update --init")
endif()
# A plain `idf.py build` must use the tuned device settings (sdkconfig.470) and
# the four-slot layout, which Software update and Firmwares need.
if(NOT DEFINED SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.470;sdkconfig.fourslot")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
option(MOS_MINIMAL "Offline Reader, calculator and timer" OFF)
option(MOS_FIRMWARE_HOST "Settings > Software update and Firmwares" ON)
# Cellular is untested, so it is left out unless you turn this off.
option(MOS_WIFI_ONLY "Wi-Fi without cellular initialization or fallback" ON)
# Components read these while project() runs, so declare them first.
option(MOS_EPD_IRQ_DIAG "Log interrupt layout, CPU clock and per-flush EPD stream faults" ON)
option(MOS_EPD_IRQ_CONTAIN "Experiment: mask Wi-Fi modem interrupt routes during each EPD refresh" OFF)
# The emulator cannot run ESP32-S31 light sleep: it stops there.
option(MOS_LIGHT_SLEEP "Stop the chip while the device sleeps (OFF: emulator)" ON)
option(MOS_POWER_LOG "Test: append sleep battery measurements to /sdcard/mos-power.txt" OFF)
project(mos_core)
if(MOS_WIFI_ONLY)
    if(MOS_MINIMAL OR MOS_OFFLINE OR MOS_CELL_SELFTEST)
        message(FATAL_ERROR "MOS_WIFI_ONLY conflicts with minimal, offline and cellular diagnostics")
    endif()
    idf_build_set_property(COMPILE_DEFINITIONS MOS_WIFI_ONLY=1 APPEND)
endif()
if(MOS_FIRMWARE_HOST)
    idf_build_set_property(COMPILE_DEFINITIONS MOS_FIRMWARE_HOST=1 APPEND)
endif()
if(MOS_MINIMAL)
    idf_build_set_property(COMPILE_DEFINITIONS MOS_MINIMAL=1 APPEND)
endif()
# Display and memory diagnostics (docs/DEBUGGING.md). On by default during the
# alpha so serial logs carry free-memory and refresh-fault details.
if(MOS_EPD_IRQ_DIAG)
    idf_build_set_property(COMPILE_DEFINITIONS MOS_EPD_IRQ_DIAG=1 APPEND)
    message(STATUS "mos: EPD interrupt diagnostics enabled")
endif()
# Test only: abort 8 s after the shell starts, every start, to prove that a
# Wi-Fi mOS update which cannot stay up is rolled back. Never ship it.
option(MOS_TEST_BOOT_CRASH "Test: crash 8 s after every start (rollback test build)" OFF)
if(MOS_TEST_BOOT_CRASH)
    idf_build_set_property(COMPILE_DEFINITIONS MOS_TEST_BOOT_CRASH=1 APPEND)
    message(WARNING "mos: MOS_TEST_BOOT_CRASH build crashes on every start")
endif()
option(MOS_WIFI_PS_NONE "Experiment: Wi-Fi power save off, as the vendor firmware" OFF)
if(MOS_WIFI_PS_NONE)
    idf_build_set_property(COMPILE_DEFINITIONS MOS_WIFI_PS_NONE=1 APPEND)
    message(STATUS "mos: Wi-Fi power save off")
endif()
if(MOS_EPD_IRQ_CONTAIN)
    idf_build_set_property(COMPILE_DEFINITIONS MOS_EPD_IRQ_CONTAIN=1 APPEND)
    message(STATUS "mos: EPD Wi-Fi interrupt containment enabled")
endif()

# The native reader uses the stock MiSans font pack.
set(MOS_FONTPACK "${CMAKE_CURRENT_LIST_DIR}/../vendor/main/assets/fonts/font.fontpack")
# The four-slot table (partitions/mos-triple.csv) has no font_data partition, so
# the reader loads the pack from SD; tools/firmware/make_install.py prepares it.
# Layouts with a font_data partition need this OFF.
option(MOS_FONTS_ON_SD "No font_data partition; fonts are read from SD" ON)
if(MOS_FONTS_ON_SD)
    message(STATUS "font_data: none (MOS_FONTS_ON_SD)")
elseif(EXISTS "${MOS_FONTPACK}")
    esptool_py_flash_to_partition(flash font_data "${MOS_FONTPACK}")
    message(STATUS "font_data: ${MOS_FONTPACK}")
else()
    message(WARNING "vendor font.fontpack missing; font_data will not be flashed")
endif()
