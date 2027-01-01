# Mos shell (W3): LVGL bring-up, home, settings, app switching, ABI ui group.
idf_component_register(
    SRCS
        "mos_shell.c"
        "shell_display.c"
        "shell_theme.c"
        "shell_ui.c"
        "shell_home.c"
        "shell_addapp.c"
        "shell_firmware_items.c"
        "shell_icons.c"
        "shell_settings.c"
        "shell_transfer.c"
        "shell_cable.c"
        "shell_wifi.c"
        "shell_bluetooth.c"
        "shell_camera.c"
        "shell_reader.c"
        "shell_follow.c"
        "shell_web.c"
        "shell_side.c"
        "shell_power.c"
        "shell_overlay.c"
        "shell_shade.c"
        "shell_api.c"
        "shell_keyboard.c"
        "shell_update.c"
        "shell_swupdate.c"
        "assets/mos_font_16.c"
        "assets/mos_font_20.c"
        "assets/mos_font_24.c"
        "assets/mos_font_28.c"
        "assets/mos_font_36.c"
        "assets/mos_icon_30.c"
    # net/ and cellular/ are optional at link time (weak hooks in shell_shade.c);
    # only their public headers are needed for the control-centre types.
    INCLUDE_DIRS "." "../../interfaces" "../../../sdk/include" "../../../services/net/include" "../../../services/cellular/include" "../reader/include" "../web/include"
    REQUIRES lvgl mos_hal services runtime camera fileshare usbdisk reader web web_engine firmware
    PRIV_REQUIRES esp_timer esp_hal_usb
)

# -Wall -Wextra for this component's sources only; LVGL and IDF headers are not
# ours to police (they generate plenty of warnings under -Wextra).
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Wno-unused-parameter)

if(MOS_APP_SWEEP)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_APP_SWEEP=1)
endif()

option(MOS_POWER_FAST_TEST "Test: sleep after 15 s and power off 20 s later" OFF)
if(MOS_POWER_FAST_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_POWER_FAST_TEST=1)
    message(WARNING "mos: MOS_POWER_FAST_TEST build powers off after 35 s without input")
endif()

option(MOS_CAMERA_AUTOTEST "Capture and decode one QR frame after boot (diagnostic only)" OFF)
if(MOS_CAMERA_AUTOTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_CAMERA_AUTOTEST=1)
endif()

option(MOS_READER_AUTOTEST "Open the native reader and a generated EPUB after boot (diagnostic only)" OFF)
if(MOS_READER_AUTOTEST)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS reader_fixture.py)
    execute_process(COMMAND ${PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/reader_fixture.py"
                    "${CMAKE_CURRENT_BINARY_DIR}/reader_fixture.inc" COMMAND_ERROR_IS_FATAL ANY)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_READER_AUTOTEST=1)
endif()

# P3-12 opt-in emulator acceptance journey: native Reader selection ->
# Make flashcard -> real installed Flashcards 0.3 handler -> Save/Cancel and
# error journeys. Diagnostic only; needs the provisioned emulator SD image from
# tools/emu/reader_flashcards/run.sh. Never part of a normal/release image.
option(MOS_READER_FLASHCARDS_AUTOTEST "Run the native Reader to installed Flashcards emulator journey after boot (diagnostic only)" OFF)
if(MOS_READER_FLASHCARDS_AUTOTEST)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../runtime")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS reader_flashcards_autotest.inc)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_READER_FLASHCARDS_AUTOTEST=1)
endif()

# Verification helper: -DMOS_WIFI_AUTOTEST=ON opens the Wi-Fi page 8 s after
# boot, so the scan path runs on a real radio without touch input. It closes
# the page 12 s later. Never part of a normal image.
option(MOS_WIFI_AUTOTEST "Open the Wi-Fi page 8 s after boot and close it 12 s later" OFF)
if(MOS_WIFI_AUTOTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_WIFI_AUTOTEST=1)
endif()
