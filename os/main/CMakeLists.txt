idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "." "../interfaces" "../../sdk/include"
    REQUIRES mos_hal services runtime shell net cellular audio starter usbdisk fileshare firmware dictionary
)

option(MOS_OFFLINE "Skip radio startup while retaining audio and installable apps" OFF)
if(MOS_OFFLINE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_OFFLINE=1)
endif()

# Verification helper: -DMOS_APP_AUTOLAUNCH=ON launches "calculator" a few
# seconds after the shell is up, so launch crashes reproduce without input.
if(MOS_APP_AUTOLAUNCH)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_APP_AUTOLAUNCH=1)
endif()

if(MOS_DICTIONARY_AUTOTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_DICTIONARY_AUTOTEST=1)
endif()
