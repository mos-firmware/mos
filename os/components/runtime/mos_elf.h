#pragma once
/* ELF32 RISC-V shared-object loader for app packages. No MMU: everything is
 * validated before it is mapped, because a bad ELF would fault the firmware.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char* name;
    void* addr;
} mos_elf_sym_t;

typedef struct {
    const mos_elf_sym_t* syms;
    uint32_t count;
} mos_elf_symtab_t;

typedef struct mos_elf_image mos_elf_image_t;

/* Reads and maps the file's PT_LOAD segments into PSRAM. No relocations yet. */
int mos_elf_load(const char* path, mos_elf_image_t** out, char* err, size_t errlen);

/* Resolves imports and applies RISC-V relocations. */
int mos_elf_relocate(mos_elf_image_t* image, const mos_elf_symtab_t* imports,
                     char* err, size_t errlen);

/* Looks up an exported symbol (mos_app_main, mos_app_pause, ...). */
void* mos_elf_export(const mos_elf_image_t* image, const char* name);

/* Last unresolved import, or NULL. */
const char* mos_elf_missing_symbol(const mos_elf_image_t* image);

/* Calls mos_app_main(1, {api}); returns its result or a negative error. */
int mos_elf_call_main(mos_elf_image_t* image, const struct mos_api* api, char* err,
                      size_t errlen);

void mos_elf_unload(mos_elf_image_t* image);

#ifdef __cplusplus
}
#endif
