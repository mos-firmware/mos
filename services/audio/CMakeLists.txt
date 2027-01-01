# Mos audio service.
#
# Ports the vendor's BLE audio chip integration (UART1 AT control, I2S slave
# transport) and adds a local MP3 player. minimp3 is vendored here (MIT, same
# copy as the vendor tree) so the component has no component-manager download
# and the decoder can be host-tested.
#
# C on purpose: no exceptions, bounded buffers, and the MP3/parser modules also
# compile on the host test harness.

set(MOS_AUDIO_OWN_SRCS
    "mos_audio.c"
    "mos_audio_backend.c"
    "mos_audio_session_model.c"
    "mos_audio_at.c"
    "mos_audio_at_parse.c"
    "mos_audio_i2s.c"
    "mos_audio_mp3.c"
    "mos_audio_wav.c"
    "mos_audio_wavrec.c"
)

idf_component_register(
    SRCS ${MOS_AUDIO_OWN_SRCS} "third_party/minimp3/minimp3.c"
    INCLUDE_DIRS
        # The public contracts live with the other OS interfaces.
        "../../os/interfaces"
        # mos_audio_session.h shares the append-only ABI snapshot/type names.
        "../../sdk/include"
    PRIV_INCLUDE_DIRS
        "."
        "third_party/minimp3"
    REQUIRES
        esp_driver_uart
        esp_driver_i2s
        esp_timer
        esp_hw_support
        # mos_board.h: expander pins for the amp and the P06 source switch.
        mos_hal
        # volume persistence (audio/volume)
        services
)

foreach(_src ${MOS_AUDIO_OWN_SRCS})
    set_source_files_properties("${_src}" PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
endforeach()

# minimp3: MP3 only, no SIMD (RISC-V), no stdio helpers (we use the callback
# API), optimised; the rest of the component stays at the project defaults.
set_source_files_properties("third_party/minimp3/minimp3.c" PROPERTIES COMPILE_OPTIONS "-O2")
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    MINIMP3_ONLY_MP3
    MINIMP3_NO_SIMD
    MINIMP3_NO_STDIO
)
# No component-wide IPO/LTO: the core image links with -fno-lto, and an LTO
# archive then fails with "plugin needed to handle lto object".

# Device evidence hook: plays the same MP3 at 16 kHz and at the native rate,
# logging configured vs measured I2S rate, underruns and stalled writes.
# Off by default; enable with idf.py -DMOS_AUDIO_SELFTEST=ON.
option(MOS_AUDIO_SELFTEST "Play a 44.1 kHz MP3 in both rates at boot and log audio status" OFF)
if(MOS_AUDIO_SELFTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_AUDIO_SELFTEST=1)
    message(STATUS "mos audio: self test enabled")
endif()

# Production session acceptance diagnostic. Off by default. Requires an
# explicit isolated-SD marker and fixture files; never writes or deletes SD
# content and never touches I2S (sink held) so no chip clock is required.
option(MOS_AUDIO_SESSION_AUTOTEST "Run real service/session fixture acceptance task (requires marker)" OFF)
if(MOS_AUDIO_SESSION_AUTOTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_AUDIO_SESSION_AUTOTEST=1)
    message(STATUS "mos audio: session autotest enabled")
endif()

# Music-rate path default for builds that never touch the setting (the normal
# case is the persisted audio/music_rate value). Off until a device proves the
# chip honours AT+SAMPLE.
option(MOS_AUDIO_MUSIC_RATE_DEFAULT "Default for the 44.1/48 kHz music path" OFF)
if(MOS_AUDIO_MUSIC_RATE_DEFAULT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_AUDIO_MUSIC_RATE_DEFAULT=1)
endif()
