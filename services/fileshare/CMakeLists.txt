# File sharing over the network (transfer mode, network transport).
#
# An esp_http_server instance that serves the microSD card to a browser:
# listing, download, upload, mkdir, rename, delete. The card stays mounted, so
# the device keeps working during a transfer (unlike USB disk mode).
#
# The public contract is os/interfaces/mos_fileshare.h; the shell's Transfer
# screen is the only caller.

idf_component_register(
    SRCS
        "mos_fileshare.c"
        "fileshare_http.c"
        "fileshare_path.c"
    INCLUDE_DIRS
        "../../os/interfaces"
        # mos_net.h only for the Wi-Fi address in the URL; the call is weak.
        "../net/include"
    REQUIRES
        esp_http_server
        fatfs
        esp_hw_support
        log
        esp_common
        freertos
        mos_hal
        services
        runtime
)

# Same warning bar as the rest of the core.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)
