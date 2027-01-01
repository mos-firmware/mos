# Mos core services (W28): persisted settings, clock, locale, shell toasts.
#
# Settings live in the "mos" NVS namespace; time comes from SNTP when Wi-Fi is
# up and from the PCF8563 on the HAL's shared I2C bus otherwise. The key
# mapping and civil-time math are ESP-IDF-free so host_test/run.sh can cover
# them without a device.

set(MOS_SVC_OWN_SRCS
    "mos_services.c"
    "mos_settings_store.c"
    "mos_time_core.c"
    "mos_time_snapshot.c"
)

idf_component_register(
    SRCS ${MOS_SVC_OWN_SRCS}
    INCLUDE_DIRS "." "../../interfaces" "../../../sdk/include"
    REQUIRES
        mos_hal
        nvs_flash
        esp_netif
        esp_driver_i2c
        esp_timer
)

foreach(_src ${MOS_SVC_OWN_SRCS})
    set_source_files_properties("${_src}" PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
endforeach()
