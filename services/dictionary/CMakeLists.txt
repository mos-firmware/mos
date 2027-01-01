# Offline dictionary lookup service (P1-07).
#
# Public contract: os/interfaces/mos_dictionary.h.
# The licensed WordNet seed DATA (data/seed.mosdict) is embedded read-only as
# a binary blob; no installable app code is compiled into the OS. Host tests
# use a seed file path instead (see host_test/run.sh).
idf_component_register(
    SRCS
        "mos_dictionary.c"
        "dictionary_format.c"
    INCLUDE_DIRS
        "."
        "../../os/interfaces"
    REQUIRES
        fatfs
        freertos
        mos_hal
        vfs
        espressif__zlib
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)

set(MOS_DICTIONARY_SEED "${CMAKE_CURRENT_SOURCE_DIR}/data/seed.mosdict")
if(EXISTS "${MOS_DICTIONARY_SEED}")
    # Exposes _binary_seed_mosdict_start/end from the basename seed.mosdict.
    target_add_binary_data(${COMPONENT_LIB} "${MOS_DICTIONARY_SEED}" BINARY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MOS_DICTIONARY_EMBEDDED_SEED=1)
    message(STATUS "services/dictionary: embedding licensed seed data")
else()
    message(WARNING "services/dictionary: data/seed.mosdict missing; seed fallback disabled")
endif()
