idf_component_register(
    SRCS "mos_firmware.c"
    INCLUDE_DIRS "." "../../interfaces" "../../../sdk/include"
    REQUIRES app_update esp_partition bootloader_support nvs_flash mbedtls
    PRIV_REQUIRES mos_hal runtime services usbdisk fileshare
)
if(MOS_FIRMWARE_HOST)
    if(NOT CONFIG_ESPTOOLPY_FLASHMODE_QIO)
        message(FATAL_ERROR "Firmware hosting needs a QIO host/bootloader; use tools/firmware/check_host.sh")
    endif()
    if(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE OR CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK)
        message(FATAL_ERROR "Firmware hosting currently requires bootloader app rollback/anti-rollback disabled")
    endif()
    target_sources(${COMPONENT_LIB} PRIVATE "firmware_core.c")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_FIRMWARE_HOST=1)
endif()
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)
