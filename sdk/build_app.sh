#!/bin/sh
# Mos SDK — compile an app directory into one freestanding RISC-V ELF.
#
#   sdk/build_app.sh -a sdk/samples/hello
#   sdk/build_app.sh -a myapp -o /tmp/app.elf
#   sdk/build_app.sh -a myapp -c ~/.espressif/tools/riscv32-esp-elf/<v>/riscv32-esp-elf/bin/riscv32-esp-elf-gcc
#
# Compiles <dir>/app.c plus every other *.c directly in the app directory into
# one PIC shared object whose entry point is mos_app_main, then verifies:
#   - the entry symbol is defined and the ELF header points into executable code
#   - the machine is RISC-V / ELF32 / DYN
#   - no symbol stays undefined except `mos_*` and the runtime list in
#     sdk/abi_symbols.txt ([runtime-exports])
#
# ABI 2.1 fields (display_refresh, dir_create, shared_read_at, secret_*,
# font_count/name/available, http_request_ex) are appended to struct mos_api.
# They are safe to call only after MOS_HAS_FIELD(api, field); a host that
# predates them reports the smaller struct_size. Touch events carry phase and
# time_ms; list clicks carry a `const int32_t*` row index.
#
# Options
#   -a, --app DIR        app directory (required)
#   -o, --output FILE    output ELF (default: DIR/build/<name>.elf)
#   -c, --compiler PATH  riscv32-esp-elf-gcc
#                        (default: $MOS_RISCV_GCC, else newest
#                         ~/.espressif/tools/riscv32-esp-elf/*, else PATH)
#   -n, --name NAME      module name for the default output (default: dir name)
#   -W, --werror         fail on compiler warnings
#   -q, --quiet          print only the output path
#   -h, --help           this text
#
# Exit codes: 0 ok, 1 usage, 2 build/verify failed.
# POSIX sh, no bashisms; runs on Linux unchanged.
set -eu

say() {
    [ "${quiet:-0}" = 1 ] || printf '%s\n' "$*" >&2
}
die() {
    printf 'build_app: %s\n' "$*" >&2
    exit 2
}
usage() {
    sed -n '2,29p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
}

app_dir=""
output=""
compiler=""
name=""
werror=0
quiet=0
extra_allow="$PWD/.build_app_allow.$$"

cleanup() {
    [ -n "${tmp:-}" ] && rm -rf "$tmp"
    rm -f "$extra_allow"
}
trap cleanup EXIT INT TERM

while [ $# -gt 0 ]; do
    case "$1" in
        -a|--app) app_dir="${2:-}"; shift 2 ;;
        -o|--output) output="${2:-}"; shift 2 ;;
        -c|--compiler) compiler="${2:-}"; shift 2 ;;
        -n|--name) name="${2:-}"; shift 2 ;;
        --allow-symbol) printf '%s\n' "${2:-}" >> "$extra_allow"; shift 2 ;;
        -W|--werror) werror=1; shift ;;
        -q|--quiet) quiet=1; shift ;;
        -h|--help) usage ;;
        *) printf 'build_app: unknown argument %s\n' "$1" >&2; usage ;;
    esac
done
[ -n "$app_dir" ] || usage
[ -d "$app_dir" ] || die "no such app directory: $app_dir"

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_dir=$(dirname -- "$script_dir")
include_dir="$script_dir/include"
abi_file="$script_dir/abi_symbols.txt"
app_path=$(CDPATH= cd -- "$app_dir" && pwd)
[ -n "$name" ] || name=$(basename -- "$app_path")
[ -f "$include_dir/mos_api.h" ] || die "missing $include_dir/mos_api.h"
[ -f "$abi_file" ] || die "missing $abi_file"

# ---------------------------------------------------------------- compiler
if [ -z "$compiler" ] && [ -n "${MOS_RISCV_GCC:-}" ]; then
    compiler="$MOS_RISCV_GCC"
fi
if [ -z "$compiler" ]; then
    compiler=$(for c in "$HOME"/.espressif/tools/riscv32-esp-elf/*/riscv32-esp-elf/bin/riscv32-esp-elf-gcc; do
        [ -x "$c" ] && printf '%s\n' "$c"
    done | sort -V | tail -n 1)
fi
if [ -z "$compiler" ]; then
    compiler=$(command -v riscv32-esp-elf-gcc 2>/dev/null || true)
fi
[ -n "$compiler" ] || die "no riscv32-esp-elf-gcc found; pass -c or set MOS_RISCV_GCC"
[ -x "$compiler" ] || die "compiler is not executable: $compiler"

machine=$("$compiler" -dumpmachine 2>/dev/null || true)
case "$machine" in
    riscv32*) ;;
    *) die "$compiler targets '$machine', not riscv32 (esp32s31 needs the RISC-V ESP-IDF toolchain)" ;;
esac

bindir=$(dirname -- "$compiler")
prefix=$(basename -- "$compiler" | sed 's/gcc$//')
tool() {
    if [ -x "$bindir/$prefix$1" ]; then printf '%s\n' "$bindir/$prefix$1"
    else command -v "$1" 2>/dev/null || true
    fi
}
readelf=$(tool readelf)
nm=$(tool nm)
objdump=$(tool objdump)
[ -n "$readelf" ] || die "readelf not found next to the compiler"

# ---------------------------------------------------------------- sources
tmp=$(mktemp -d "${TMPDIR:-/tmp}/mos-build.XXXXXX") || die "mktemp failed"
: > "$tmp/sources"
if [ -f "$app_path/app.c" ]; then
    printf '%s\n' "$app_path/app.c" >> "$tmp/sources"
fi
for src in "$app_path"/*.c; do
    [ -f "$src" ] || continue
    [ "$src" = "$app_path/app.c" ] && continue
    printf '%s\n' "$src" >> "$tmp/sources"
done
# Optional vendored C engine directory (<app>/engine/*.c). Engine
# sources are compiled with warnings off; the app's own files stay strict.
if [ -d "$app_path/engine" ]; then
    for src in "$app_path"/engine/*.c; do
        [ -f "$src" ] || continue
        printf '%s\n' "$src" >> "$tmp/sources"
    done
fi
[ -s "$tmp/sources" ] || die "no C sources in $app_path (expected app.c or *.c)"

arch="-mabi=ilp32f -march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_xesploop_xespv"
common="-nostdlib -nostartfiles -ffreestanding -fPIC -fdata-sections -ffunction-sections -fvisibility=hidden -Os -Wall -Wextra"
[ "$werror" = 1 ] && common="$common -Werror"
common="$common -I$include_dir"
if [ -d "$app_path/compat" ]; then
    common="$common -I$app_path/compat"
fi
if [ -d "$app_path/engine" ]; then
    common="$common -I$app_path/engine"
fi

say "compiler: $compiler"
say "app:      $name ($app_path)"
say "abi:      $(sed -n 's/^# ABI version:[[:space:]]*//p' "$abi_file" | head -n 1) (sdk/include/mos_api.h)"

# ---------------------------------------------------------------- compile
while IFS= read -r src; do
    obj="$tmp/$(basename -- "$src" .c).o"
    say "  cc  $(basename -- "$src")"
    flags="$common"
    case "$src" in
        */engine/*) flags="$flags -w" ;;
    esac
    # shellcheck disable=SC2086  # intentional word splitting of the flag lists
    "$compiler" $arch $flags -c "$src" -o "$obj" || die "compile failed: $src"
done < "$tmp/sources"

# Entry point must be defined by the app, not left to the linker default.
if ! "$nm" -g --defined-only "$tmp"/*.o 2>/dev/null | awk '{print $NF}' | grep -qx mos_app_main; then
    die "the app does not define mos_app_main (ABI entry point)"
fi

# ---------------------------------------------------------------- link
[ -n "$output" ] || output="$app_path/build/$name.elf"
mkdir -p "$(dirname -- "$output")"
say "  ld  $(basename -- "$output")"
# shellcheck disable=SC2086
"$compiler" $arch -nostdlib -nostartfiles -ffreestanding -fPIC -shared \
    -Wl,--gc-sections,-e,mos_app_main,--strip-all -Wl,--build-id=none \
    "$tmp"/*.o -o "$output" || die "link failed"

# ---------------------------------------------------------------- verify ELF
header=$("$readelf" -hW "$output")
class=$(printf '%s\n' "$header" | awk '/Class:/ {print $2}')
etype=$(printf '%s\n' "$header" | awk '/Type:/ {print $2}')
emachine=$(printf '%s\n' "$header" | awk '/Machine:/ {print $2}')
entry=$(printf '%s\n' "$header" | awk '/Entry point address:/ {print $4}')

[ "$class" = "ELF32" ] || die "expected ELF32, got $class"
[ "$etype" = "DYN" ] || die "expected a shared object (DYN), got $etype"
case "$emachine" in
    RISC-V*) ;;
    *) die "expected RISC-V machine, got '$emachine'" ;;
esac
case "$entry" in
    ""|0|0x0|0x00000000) die "entry point is 0 (mos_app_main was not linked)" ;;
esac

# e_entry must land inside an executable PT_LOAD segment.
"$readelf" -lW "$output" | awk '$1=="LOAD" {
        exec = 0
        for (i = 7; i <= NF; i++) if ($i == "E") exec = 1
        print $3, $6, exec
    }' > "$tmp/segments"
entry_ok=0
entry_where=""
while read -r vaddr memsz exec; do
    [ "$exec" = 1 ] || continue
    if [ $((entry)) -ge $((vaddr)) ] && [ $((entry)) -lt $((vaddr + memsz)) ]; then
        entry_ok=1
        entry_where="$vaddr..$(printf '0x%x' $((vaddr + memsz)))"
    fi
done < "$tmp/segments"
[ "$entry_ok" = 1 ] || die "entry $entry is not inside an executable PT_LOAD segment (mos_app_main missing?)"

# ---------------------------------------------------------------- verify imports
awk '
    /^[[:space:]]*\[/ { section = $0; sub(/^[[:space:]]*\[/, "", section); sub(/\].*$/, "", section); next }
    /^[[:space:]]*(#|$)/ { next }
    section == "runtime-exports" { print $1 }
' "$abi_file" > "$tmp/allowed"
[ -f "$extra_allow" ] && cat "$extra_allow" >> "$tmp/allowed"
sort -u "$tmp/allowed" -o "$tmp/allowed"

"$readelf" --dyn-syms -W "$output" |
    awk '$7 == "UND" && $8 != "" {print $8}' |
    sed 's/@.*$//' | sort -u > "$tmp/undef"

bad=0
resolved=0
while IFS= read -r sym; do
    [ -n "$sym" ] || continue
    case "$sym" in
        mos_*) resolved=$((resolved + 1)); continue ;;
    esac
    if grep -qxF "$sym" "$tmp/allowed"; then
        resolved=$((resolved + 1))
        continue
    fi
    printf 'build_app: unsupported runtime symbol: %s\n' "$sym" >&2
    bad=$((bad + 1))
done < "$tmp/undef"

if [ "$bad" -gt 0 ]; then
    rm -f "$output"
    die "$bad unresolved symbol(s) — see sdk/abi_symbols.txt; the app must not call libc/LVGL directly"
fi

# ---------------------------------------------------------------- report
size=$(stat -c %s "$output" 2>/dev/null || wc -c < "$output" | tr -d ' ')
say "entry:    mos_app_main @ $entry (PT_LOAD $entry_where)"
say "imports:  $resolved resolved by the runtime, 0 unresolved"
[ "$resolved" -eq 0 ] || sed 's/^/          /' "$tmp/undef" >&2
if [ -n "$objdump" ]; then
    say "size:     $size bytes"
fi
printf '%s\n' "$output"
