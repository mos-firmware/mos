# USB disk mode.
#
# Exposes the microSD card to a PC over USB-C as a mass-storage device, using
# esp_tinyusb's MSC class with the raw sdmmc card as the medium. See README.md.
#
# Two build switches exist for bring-up on hardware, before the Settings row:
#   -DMOS_USBDISK_AUTOTEST=ON     enter 8 s after boot, leave after 60 s
#   -DMOS_USBDISK_KEY_TRIGGER=ON  any HAL key toggles disk mode (steals keys)

option(MOS_USBDISK_AUTOTEST "Enter USB disk mode 8 s after boot and leave after 60 s" OFF)
option(MOS_USBDISK_KEY_TRIGGER "Bring-up: any HAL key toggles disk mode (steals key events)" OFF)

idf_component_register(
    SRCS
        "mos_usbdisk.c"
        "usbdisk_sd.c"
        "usbdisk_msc.c"
    INCLUDE_DIRS
        "."
        "../../os/interfaces"
    REQUIRES
        espressif__esp_tinyusb
        fatfs
        sdmmc
        esp_driver_sdmmc
        esp_driver_gpio
        esp_hal_usb
        esp_common
        freertos
        log
        mos_hal
        runtime
)

if(MOS_USBDISK_AUTOTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_USBDISK_AUTOTEST=1)
    message(STATUS "usbdisk: autotest enabled (enter at 8 s, leave at 68 s)")
endif()

if(MOS_USBDISK_KEY_TRIGGER)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_USBDISK_KEY_TRIGGER=1)
    message(STATUS "usbdisk: key trigger enabled (bring-up only, steals key events)")
endif()

# The card-hand-off code runs on every task boundary; keep the same warning bar
# as the rest of the core.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)
