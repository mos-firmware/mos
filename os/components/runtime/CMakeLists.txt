idf_component_register(
    SRCS
        "mos_runtime.c"
        "mos_catalog.c"
        "mos_registry.c"
        "mos_pkg.c"
        "mos_zip.c"
        "mos_json.c"
        "mos_manifest.c"
        "mos_elf.c"
        "mos_abi.c"
        "mos_storage_replace.c"
        "mos_reading_context.c"
        "mos_intents.c"
        "mos_secrets.c"
        "mos_http.c"
        "mos_redact.c"
        "mos_paths.c"
        "mos_hash.c"
        "mos_update.c"
        "mos_update_core.c"
        "mos_platform_target.c"
    INCLUDE_DIRS
        "."
        "../../interfaces"
        "../../../sdk/include"
        # Adapter over services/net. Not in REQUIRES: net PRIV_REQUIRES runtime
        # for the secret store, so a real dependency would be a cycle. The calls
        # are weak and resolve when main's REQUIRES links net into the image.
        "../../../services/net/include"
    REQUIRES mos_hal services mbedtls esp_rom nvs_flash lwip esp_app_format
        # The ABI 2.3 audio wrappers are thin adapters over the audio service
        # (services/audio). One-way: audio never depends on runtime.
        audio
)

# P1-08 emulator diagnostic is opt-in at configure time and absent from release
# builds. It compiles the internal fault hook plus the real FAT/VFS wrapper path
# diagnostic in mos_storage_replace.c; boot logs
# "operation=storage_replace stage=emu_diag result=PASS|FAIL".
if(DEFINED ENV{MOS_STORAGE_REPLACE_EMU_DIAG} AND
   NOT "$ENV{MOS_STORAGE_REPLACE_EMU_DIAG}" STREQUAL "" AND
   NOT "$ENV{MOS_STORAGE_REPLACE_EMU_DIAG}" STREQUAL "0")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        MOS_STORAGE_REPLACE_EMU_DIAG=1
        MOS_STORAGE_REPLACE_TEST_HOOKS=1)
endif()
