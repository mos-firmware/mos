# Mos cellular service: NT26 4G modem, data phase.
#
# The module speaks a framed UART-ethernet protocol (not AT on the wire) over
# UART2 at 2 Mbaud with MRDY/SRDY flow control. The framing driver and the UHCI
# DMA controller are ported from the vendor tree; iot_eth (Apache-2.0, Espressif)
# is vendored so this component needs no component-manager download.
#
# C++ is used internally; the only public surface is include/mos_cellular.h.

set(MOS_CELL_OWN_SRCS
    "mos_cellular.cc"
    "mos_cell_modem.cc"
    "mos_cell_uhci.cc"
    "mos_cell_policy.c"
)

set(MOS_CELL_VENDOR_SRCS
    "iot_eth/iot_eth.c"
    "iot_eth/iot_eth_netif_glue.c"
)

idf_component_register(
    SRCS ${MOS_CELL_OWN_SRCS} ${MOS_CELL_VENDOR_SRCS}
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "."
        "iot_eth"
    REQUIRES
        esp_driver_uart
        esp_driver_dma
        esp_driver_gpio
        esp_hal_uart
        esp_hw_support
        esp_pm
        esp_mm
        esp_netif
        esp_event
        esp_timer
        lwip
        nvs_flash
        # mos_board.h: expander/rail facts for this board.
        mos_hal
)

foreach(_src ${MOS_CELL_OWN_SRCS})
    set_source_files_properties("${_src}" PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
endforeach()
