/* ELF32 little-endian RISC-V loader.
 *
 * The app image is a position-independent shared object (ET_DYN) linked at
 * vaddr 0; we map every PT_LOAD into one contiguous PSRAM block, apply the
 * dynamic relocations and resolve undefined symbols against the runtime table.
 * "vaddr" always means the link-time virtual address; "reloc_base" is the
 * runtime address that vaddr 0 maps to.
 */
#include <stdio.h>
#include <string.h>

#include "mos_elf.h"
#include "mos_rt.h"

#define EM_RISCV 243
#define PT_LOAD 1
#define PT_DYNAMIC 2
#define ET_DYN 3

#define DT_NULL 0
#define DT_PLTRELSZ 2
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_REL 17
#define DT_RELSZ 18
#define DT_RELENT 19
#define DT_PLTREL 20
#define DT_JMPREL 23

#define ELF_MAX_PHDRS 16
#define ELF_MAX_DYNAMIC (1024 * 4)
#define ELF_MAX_SYMS 4096
#define ELF_MAX_RELOCS 16384
#define ELF_PAGE 4096u

#define R_RISCV_NONE 0
#define R_RISCV_32 1
#define R_RISCV_64 2
#define R_RISCV_RELATIVE 3
#define R_RISCV_COPY 4
#define R_RISCV_JUMP_SLOT 5
#define R_RISCV_GLOB_DAT 6
#define R_RISCV_32_PCREL 57
#define R_RISCV_IRELATIVE 58

typedef struct __attribute__((packed)) {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} elf32_header_t;

typedef struct __attribute__((packed)) {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} elf32_phdr_t;

typedef struct __attribute__((packed)) {
    int32_t d_tag;
    uint32_t d_val;
} elf32_dyn_t;

typedef struct __attribute__((packed)) {
    uint32_t st_name;
    uint32_t st_value;
    uint32_t st_size;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
} elf32_sym_t;

typedef struct __attribute__((packed)) {
    uint32_t r_offset;
    uint32_t r_info;
} elf32_rel_t;

typedef struct __attribute__((packed)) {
    uint32_t r_offset;
    uint32_t r_info;
    int32_t r_addend;
} elf32_rela_t;

struct mos_elf_image {
    uint8_t* image;
    uint32_t image_size;
    uint32_t base_vaddr;
    uint32_t reloc_base;
    uint32_t entry_vaddr;
    uint32_t entry;
    const elf32_sym_t* dynsym;
    uint32_t dynsym_count;
    const char* dynstr;
    uint32_t dynstr_size;
    const elf32_dyn_t* dynamic;
    uint32_t dyn_count;
    char missing[80];
};

static void fail(char* err, size_t errlen, const char* message) {
    if (err != NULL && errlen > 0) {
        snprintf(err, errlen, "%s", message);
    }
}

static bool in_span(const mos_elf_image_t* image, uint64_t vaddr, uint64_t size) {
    if (vaddr < image->base_vaddr) {
        return false;
    }
    uint64_t offset = vaddr - image->base_vaddr;
    return offset <= image->image_size && size <= image->image_size - offset;
}

static const elf32_sym_t* sym_at(const mos_elf_image_t* image, uint32_t index) {
    if (image->dynsym == NULL || index >= image->dynsym_count) {
        return NULL;
    }
    return &image->dynsym[index];
}

static const char* sym_name(const mos_elf_image_t* image, uint32_t name_offset) {
    if (image->dynstr == NULL || name_offset >= image->dynstr_size) {
        return NULL;
    }
    const char* name = image->dynstr + name_offset;
    size_t max = image->dynstr_size - name_offset;
    if (memchr(name, '\0', max) == NULL) {
        return NULL;
    }
    return name;
}

/* Reads the dynamic table and fills dynsym/dynstr. */
static int read_dynamic(mos_elf_image_t* image, const uint8_t* file,
                        const elf32_phdr_t* phdrs, int phnum, char* err,
                        size_t errlen) {
    const elf32_phdr_t* dyn = NULL;
    for (int i = 0; i < phnum; ++i) {
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn = &phdrs[i];
            break;
        }
    }
    if (dyn == NULL || dyn->p_memsz < sizeof(elf32_dyn_t)) {
        fail(err, errlen, "ELF has no dynamic section");
        return -1;
    }
    (void)file;
    if (!in_span(image, dyn->p_vaddr, dyn->p_memsz)) {
        fail(err, errlen, "dynamic section is out of range");
        return -1;
    }
    uint32_t count = dyn->p_memsz / sizeof(elf32_dyn_t);
    if (count > ELF_MAX_DYNAMIC) {
        count = ELF_MAX_DYNAMIC;
    }
    const elf32_dyn_t* entries =
        (const elf32_dyn_t*)(image->image + (dyn->p_vaddr - image->base_vaddr));
    uint32_t symtab = 0, strtab = 0, strsz = 0, hash = 0;
    bool have_symtab = false, have_strtab = false;
    uint32_t dyn_used = 0;
    for (uint32_t i = 0; i < count; ++i) {
        dyn_used = i + 1;
        switch (entries[i].d_tag) {
        case DT_NULL:
            i = count; /* stop */
            break;
        case DT_SYMTAB:
            symtab = entries[i].d_val;
            have_symtab = true;
            break;
        case DT_STRTAB:
            strtab = entries[i].d_val;
            have_strtab = true;
            break;
        case DT_STRSZ:
            strsz = entries[i].d_val;
            break;
        case DT_HASH:
            hash = entries[i].d_val;
            break;
        default:
            break;
        }
    }
    if (!have_symtab || !have_strtab || strsz == 0) {
        fail(err, errlen, "ELF has no dynamic symbol or string table");
        return -1;
    }
    if (!in_span(image, symtab, sizeof(elf32_sym_t)) ||
        !in_span(image, strtab, strsz)) {
        fail(err, errlen, "dynamic tables are out of range");
        return -1;
    }
    image->dynsym = (const elf32_sym_t*)(image->image + (symtab - image->base_vaddr));
    image->dynstr = (const char*)(image->image + (strtab - image->base_vaddr));
    image->dynstr_size = strsz;

    uint32_t sym_count = 0;
    if (hash != 0) {
        if (!in_span(image, hash, 8)) {
            fail(err, errlen, "dynamic hash table is out of range");
            return -1;
        }
        const uint32_t* words =
            (const uint32_t*)(image->image + (hash - image->base_vaddr));
        sym_count = words[1];
        uint64_t table = 8ull + 4ull * words[0] + 4ull * sym_count;
        if (!in_span(image, hash, table)) {
            fail(err, errlen, "dynamic hash table is truncated");
            return -1;
        }
    } else if (strtab > symtab) {
        sym_count = (strtab - symtab) / sizeof(elf32_sym_t);
    }
    if (sym_count == 0 || sym_count > ELF_MAX_SYMS) {
        fail(err, errlen, "dynamic symbol count is invalid");
        return -1;
    }
    if (!in_span(image, symtab, (uint64_t)sym_count * sizeof(elf32_sym_t))) {
        fail(err, errlen, "dynamic symbol table is truncated");
        return -1;
    }
    image->dynsym_count = sym_count;
    image->dynamic = entries;
    image->dyn_count = dyn_used;
    return 0;
}

int mos_elf_load(const char* path, mos_elf_image_t** out, char* err, size_t errlen) {
    if (path == NULL || out == NULL) {
        fail(err, errlen, "bad ELF path");
        return -1;
    }
    *out = NULL;
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        fail(err, errlen, "cannot open the app binary");
        return -1;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        fail(err, errlen, "cannot seek the app binary");
        return -1;
    }
    long length = ftell(file);
    if (length < (long)sizeof(elf32_header_t) || length > (long)MOS_RT_MAX_ELF) {
        fclose(file);
        fail(err, errlen, "app binary size is invalid");
        return -1;
    }
    uint8_t* data = (uint8_t*)mos_rt_alloc((size_t)length);
    if (data == NULL) {
        fclose(file);
        fail(err, errlen, "no memory for the app binary");
        return -1;
    }
    if (fseek(file, 0, SEEK_SET) != 0 ||
        fread(data, 1, (size_t)length, file) != (size_t)length) {
        mos_rt_free(data);
        fclose(file);
        fail(err, errlen, "cannot read the app binary");
        return -1;
    }
    fclose(file);

    elf32_header_t header;
    memcpy(&header, data, sizeof(header));
    if (memcmp(header.e_ident, "\x7f" "ELF", 4) != 0 || header.e_ident[4] != 1 ||
        header.e_ident[5] != 1 || header.e_ident[6] != 1) {
        mos_rt_free(data);
        fail(err, errlen, "not a 32-bit little-endian ELF");
        return -1;
    }
    if (header.e_type != ET_DYN) {
        mos_rt_free(data);
        fail(err, errlen, "app binary is not a shared object");
        return -1;
    }
    if (header.e_machine != EM_RISCV) {
        mos_rt_free(data);
        fail(err, errlen, "app binary is not RISC-V");
        return -1;
    }
    if (header.e_phentsize != sizeof(elf32_phdr_t) || header.e_phnum == 0 ||
        header.e_phnum > ELF_MAX_PHDRS ||
        (uint64_t)header.e_phoff + (uint64_t)header.e_phnum * header.e_phentsize >
            (uint64_t)length) {
        mos_rt_free(data);
        fail(err, errlen, "invalid program header table");
        return -1;
    }
    const elf32_phdr_t* phdrs = (const elf32_phdr_t*)(data + header.e_phoff);

    uint64_t vaddr_min = UINT64_MAX;
    uint64_t vaddr_max = 0;
    int loads = 0;
    for (int i = 0; i < header.e_phnum; ++i) {
        const elf32_phdr_t* ph = &phdrs[i];
        if (ph->p_type != PT_LOAD) {
            continue;
        }
        if (ph->p_memsz == 0) {
            continue;
        }
        if (ph->p_filesz > ph->p_memsz ||
            (uint64_t)ph->p_offset + ph->p_filesz > (uint64_t)length) {
            mos_rt_free(data);
            fail(err, errlen, "loadable segment is out of range");
            return -1;
        }
        if (ph->p_align > 1 && (ph->p_vaddr % ph->p_align) != (ph->p_offset % ph->p_align)) {
            mos_rt_free(data);
            fail(err, errlen, "loadable segment alignment is invalid");
            return -1;
        }
        if (ph->p_vaddr < vaddr_min) {
            vaddr_min = ph->p_vaddr;
        }
        if ((uint64_t)ph->p_vaddr + ph->p_memsz > vaddr_max) {
            vaddr_max = (uint64_t)ph->p_vaddr + ph->p_memsz;
        }
        ++loads;
    }
    if (loads == 0 || vaddr_max <= vaddr_min) {
        mos_rt_free(data);
        fail(err, errlen, "ELF has no loadable segments");
        return -1;
    }
    uint32_t base = (uint32_t)(vaddr_min & ~(uint64_t)(ELF_PAGE - 1));
    uint64_t span = (vaddr_max - base + ELF_PAGE - 1) & ~(uint64_t)(ELF_PAGE - 1);
    if (span == 0 || span > MOS_RT_MAX_ELF) {
        mos_rt_free(data);
        fail(err, errlen, "ELF image span is invalid");
        return -1;
    }
    uint8_t* image = (uint8_t*)mos_rt_alloc_exec((size_t)span);
    if (image == NULL) {
        mos_rt_free(data);
        fail(err, errlen, "no PSRAM for the app image");
        return -1;
    }
    memset(image, 0, (size_t)span);
    for (int i = 0; i < header.e_phnum; ++i) {
        const elf32_phdr_t* ph = &phdrs[i];
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        memcpy(image + (ph->p_vaddr - base), data + ph->p_offset, ph->p_filesz);
    }
    mos_elf_image_t* result = (mos_elf_image_t*)mos_rt_alloc(sizeof(*result));
    if (result == NULL) {
        mos_rt_free(image);
        mos_rt_free(data);
        fail(err, errlen, "no memory for the loader state");
        return -1;
    }
    memset(result, 0, sizeof(*result));
    result->image = image;
    result->image_size = (uint32_t)span;
    result->base_vaddr = base;
    result->reloc_base = (uint32_t)((uintptr_t)image - base);
    result->entry_vaddr = header.e_entry;

    if (read_dynamic(result, data, phdrs, header.e_phnum, err, errlen) != 0) {
        mos_elf_unload(result);
        mos_rt_free(data);
        return -1;
    }
    mos_rt_free(data);
    *out = result;
    return 0;
}

static bool find_export_defined(const mos_elf_image_t* image, const char* name,
                                uint32_t* value) {
    for (uint32_t i = 0; i < image->dynsym_count; ++i) {
        const elf32_sym_t* sym = &image->dynsym[i];
        if (sym->st_shndx == 0) {
            continue;
        }
        const char* sym_name_value = sym_name(image, sym->st_name);
        if (sym_name_value != NULL && strcmp(sym_name_value, name) == 0) {
            *value = sym->st_value;
            return true;
        }
    }
    return false;
}

void* mos_elf_export(const mos_elf_image_t* image, const char* name) {
    if (image == NULL || name == NULL) {
        return NULL;
    }
    uint32_t value = 0;
    if (!find_export_defined(image, name, &value)) {
        return NULL;
    }
    if (!in_span(image, value, 1)) {
        return NULL;
    }
    return (void*)(uintptr_t)(image->reloc_base + value);
}

const char* mos_elf_missing_symbol(const mos_elf_image_t* image) {
    return image != NULL && image->missing[0] != '\0' ? image->missing : NULL;
}

typedef struct {
    uint32_t start;
    uint32_t end;
} applied_range_t;

static bool range_applied(const applied_range_t* ranges, int count, uint32_t start,
                          uint32_t end) {
    for (int i = 0; i < count; ++i) {
        if (start >= ranges[i].start && end <= ranges[i].end) {
            return true;
        }
    }
    return false;
}

static int apply_table(mos_elf_image_t* image, const mos_elf_symtab_t* imports,
                       uint32_t rel_vaddr, uint32_t rel_size, bool rela,
                       applied_range_t* ranges, int* range_count, char* err,
                       size_t errlen) {
    if (rel_size == 0) {
        return 0;
    }
    uint32_t entry_size = rela ? sizeof(elf32_rela_t) : sizeof(elf32_rel_t);
    if (rel_size % entry_size != 0 || !in_span(image, rel_vaddr, rel_size)) {
        fail(err, errlen, "relocation table is invalid");
        return -1;
    }
    if (*range_count < 4) {
        ranges[*range_count].start = rel_vaddr;
        ranges[*range_count].end = rel_vaddr + rel_size;
        ++*range_count;
    }
    uint32_t count = rel_size / entry_size;
    if (count > ELF_MAX_RELOCS) {
        fail(err, errlen, "too many relocations");
        return -1;
    }
    const uint8_t* table =
        image->image + (rel_vaddr - image->base_vaddr);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t r_offset;
        uint32_t r_info;
        int32_t r_addend = 0;
        if (rela) {
            const elf32_rela_t* rel = (const elf32_rela_t*)(table + i * entry_size);
            r_offset = rel->r_offset;
            r_info = rel->r_info;
            r_addend = rel->r_addend;
        } else {
            const elf32_rel_t* rel = (const elf32_rel_t*)(table + i * entry_size);
            r_offset = rel->r_offset;
            r_info = rel->r_info;
        }
        uint32_t type = r_info & 0xFF;
        uint32_t sym_index = r_info >> 8;
        if (type == R_RISCV_NONE) {
            continue;
        }
        if (r_offset < image->base_vaddr) {
            fail(err, errlen, "relocation offset is out of range");
            return -1;
        }
        uint32_t offset = r_offset - image->base_vaddr;
        uint32_t width = (type == R_RISCV_64) ? 8u : 4u;
        if (offset > image->image_size || width > image->image_size - offset) {
            fail(err, errlen, "relocation target is out of range");
            return -1;
        }
        if (!rela) {
            uint32_t current = 0;
            memcpy(&current, image->image + offset, 4);
            r_addend = (int32_t)current;
        }
        uint32_t value32 = 0;
        uint64_t value64 = 0;
        const elf32_sym_t* sym = NULL;
        const char* name = NULL;
        uint32_t S = 0;
        if (type == R_RISCV_RELATIVE) {
            value32 = image->reloc_base + (uint32_t)r_addend;
        } else {
            if (sym_index == 0 || (sym = sym_at(image, sym_index)) == NULL) {
                fail(err, errlen, "relocation references an invalid symbol");
                return -1;
            }
            name = sym_name(image, sym->st_name);
            if (sym->st_shndx != 0) {
                if (!in_span(image, sym->st_value, 1)) {
                    fail(err, errlen, "relocation symbol is out of range");
                    return -1;
                }
                S = image->reloc_base + sym->st_value;
            } else if (name != NULL) {
                S = 0;
                for (uint32_t s = 0; imports != NULL && s < imports->count; ++s) {
                    if (imports->syms[s].name != NULL && imports->syms[s].addr != NULL &&
                        strcmp(imports->syms[s].name, name) == 0) {
                        S = (uint32_t)(uintptr_t)imports->syms[s].addr;
                        break;
                    }
                }
                if (S == 0) {
                    size_t n = 0;
                    image->missing[0] = '\0';
                    if (name != NULL) {
                        while (name[n] != '\0' && n + 1 < sizeof(image->missing)) {
                            image->missing[n] = name[n];
                            ++n;
                        }
                    }
                    image->missing[n] = '\0';
                    fail(err, errlen, "unresolved import");
                    return -1;
                }
            } else {
                fail(err, errlen, "import has an invalid name");
                return -1;
            }
            switch (type) {
            case R_RISCV_32:
                value32 = S + (uint32_t)r_addend;
                break;
            case R_RISCV_64:
                value64 = (uint64_t)S + (uint64_t)(int64_t)r_addend;
                break;
            case R_RISCV_JUMP_SLOT:
            case R_RISCV_GLOB_DAT:
                value32 = S;
                break;
            case R_RISCV_32_PCREL:
                value32 = S + (uint32_t)r_addend -
                          (image->reloc_base + r_offset);
                break;
            case R_RISCV_COPY:
                fail(err, errlen, "copy relocations are not supported");
                return -1;
            case R_RISCV_IRELATIVE:
                fail(err, errlen, "ifunc relocations are not supported");
                return -1;
            default:
                fail(err, errlen, "unsupported relocation type");
                return -1;
            }
        }
        if (width == 8) {
            memcpy(image->image + offset, &value64, 8);
        } else {
            memcpy(image->image + offset, &value32, 4);
        }
    }
    return 0;
}

int mos_elf_relocate(mos_elf_image_t* image, const mos_elf_symtab_t* imports,
                     char* err, size_t errlen) {
    if (image == NULL || image->image == NULL) {
        fail(err, errlen, "no ELF image");
        return -1;
    }
    if (image->dynsym == NULL) {
        fail(err, errlen, "ELF has no dynamic symbols");
        return -1;
    }
    if (image->dynamic == NULL || image->dyn_count == 0) {
        fail(err, errlen, "ELF has no dynamic entries");
        return -1;
    }
    const elf32_dyn_t* entries = image->dynamic;
    uint32_t rela = 0, relasz = 0, rel = 0, relsz = 0, jmprel = 0, pltrelsz = 0;
    int32_t pltrel = DT_REL;
    for (uint32_t i = 0; i < image->dyn_count; ++i) {
        if (entries[i].d_tag == DT_NULL) {
            break;
        }
        switch (entries[i].d_tag) {
        case DT_RELA: rela = entries[i].d_val; break;
        case DT_RELASZ: relasz = entries[i].d_val; break;
        case DT_REL: rel = entries[i].d_val; break;
        case DT_RELSZ: relsz = entries[i].d_val; break;
        case DT_JMPREL: jmprel = entries[i].d_val; break;
        case DT_PLTRELSZ: pltrelsz = entries[i].d_val; break;
        case DT_PLTREL: pltrel = (int32_t)entries[i].d_val; break;
        default: break;
        }
    }
    applied_range_t ranges[4];
    int range_count = 0;
    if (rela != 0 && relasz != 0) {
        if (apply_table(image, imports, rela, relasz, true, ranges, &range_count, err,
                        errlen) != 0) {
            return -1;
        }
    }
    if (rel != 0 && relsz != 0) {
        if (apply_table(image, imports, rel, relsz, false, ranges, &range_count, err,
                        errlen) != 0) {
            return -1;
        }
    }
    if (jmprel != 0 && pltrelsz != 0 &&
        !range_applied(ranges, range_count, jmprel, jmprel + pltrelsz)) {
        if (apply_table(image, imports, jmprel, pltrelsz, pltrel == DT_RELA, ranges,
                        &range_count, err, errlen) != 0) {
            return -1;
        }
    }
    if (image->entry_vaddr != 0) {
        if (!in_span(image, image->entry_vaddr, 1)) {
            fail(err, errlen, "entry point is out of range");
            return -1;
        }
        image->entry = image->reloc_base + image->entry_vaddr;
    } else {
        uint32_t value = 0;
        if (!find_export_defined(image, MOS_APP_MAIN_NAME, &value)) {
            fail(err, errlen, "app does not export mos_app_main");
            return -1;
        }
        image->entry = image->reloc_base + value;
    }
    mos_rt_sync_exec(image->image, image->image_size);
    return 0;
}

int mos_elf_call_main(mos_elf_image_t* image, const struct mos_api* api, char* err,
                      size_t errlen) {
    if (image == NULL || image->entry == 0) {
        fail(err, errlen, "no app entry point");
        return -1;
    }
    typedef int (*app_main_fn)(int, char**);
    app_main_fn entry = (app_main_fn)(uintptr_t)image->entry;
    char* argv[1];
    argv[0] = (char*)(uintptr_t)api;
    return entry(1, argv);
}

void mos_elf_unload(mos_elf_image_t* image) {
    if (image == NULL) {
        return;
    }
    if (image->image != NULL) {
        mos_rt_free(image->image);
    }
    mos_rt_free(image);
}
