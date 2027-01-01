idf_component_register(
    SRCS "starter.c" "starter_complete.c"
    INCLUDE_DIRS "." "../../interfaces"
    REQUIRES mos_hal runtime
)

# Collect the app packages that ship with this firmware and embed them as one
# blob. Generated at configure time so target_add_binary_data sees the file.
find_package(Python3 COMPONENTS Interpreter QUIET)
set(STARTER_PACK "${CMAKE_CURRENT_BINARY_DIR}/starter.pack")
set(MOS_STARTER_APPS_DIR "${CMAKE_SOURCE_DIR}/../apps" CACHE PATH
    "Directory containing the starter packages for this firmware profile")
if(Python3_Interpreter_FOUND)
    set(PACK_OPTIONS "")
    if(MOS_MINIMAL)
        set(PACK_OPTIONS --minimal)
    endif()
    execute_process(
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/make_pack.py"
                --apps "${MOS_STARTER_APPS_DIR}" --out "${STARTER_PACK}" ${PACK_OPTIONS}
        RESULT_VARIABLE STARTER_RC
        OUTPUT_VARIABLE STARTER_OUT
        ERROR_VARIABLE STARTER_ERR)
    if(NOT STARTER_RC EQUAL 0)
        if(MOS_MINIMAL)
            message(FATAL_ERROR "minimal starter pack failed: ${STARTER_ERR}")
        endif()
        message(WARNING "starter pack failed: ${STARTER_ERR}")
        file(WRITE "${STARTER_PACK}" "")
    else()
        message(STATUS "starter: ${STARTER_OUT}")
    endif()
else()
    message(WARNING "python3 not found; no starter apps in this build")
    file(WRITE "${STARTER_PACK}" "")
endif()

target_add_binary_data(${COMPONENT_LIB} "${STARTER_PACK}" BINARY)
