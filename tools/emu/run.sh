#!/bin/sh
# Mos emulator harness (MVP, data-only board model).
#
# Merges the flash image out of a Mos core build directory and boots it on
# Espressif's esp-emu with the Metalio E-INK 4 Plus board model, then checks a
# console marker (default: "shell ready"). See docs/EMULATOR.md.
#
# POSIX sh, no sudo, LF endings.
set -u

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)

# Framebuffer geometry of the UI canvas (mos_hal_epd.c: MOS_PANEL_UI_*, stride 88).
FB_WIDTH=684
FB_HEIGHT=1216
FB_STRIDE=88
FB_BYTES=$((FB_STRIDE * FB_HEIGHT))   # 107008

BUILD_DIR=int8
MERGE_ONLY=0
SCREENSHOT=
TIMEOUT=30
EXPECT="shell ready"
USE_REGISTERS=0
BOARD=$HERE/board/metalio-e-ink4-plus.json
SD_IMAGE=$HERE/board/sd.img
if [ -n "${MOS_EMU_BOARD_DIR:-}" ]; then
    # cosim resolves sd.img relative to its JSON, not the runner's cwd.
    cp "$BOARD" "$MOS_EMU_BOARD_DIR/metalio-e-ink4-plus.json" || exit 1
    BOARD=$MOS_EMU_BOARD_DIR/metalio-e-ink4-plus.json
    SD_IMAGE=$MOS_EMU_BOARD_DIR/sd.img
fi
SD_SIZE_MB=64
RESET_SD=0
IMAGE=
LOG=
ELF=
CONTROL_PORT=5556
GDB_PORT=3333
REBUILD=0
EMU_PID=
EMU_RC=0

usage() {
    cat <<'EOF'
Mos emulator harness: boot the core image on esp-emu with the board model.

Usage: tools/emu/run.sh [options]

Options:
  --build-dir DIR     Build directory under os/build/ (default: int8)
  --merge-only        Build the merged flash image and exit
  --screenshot FILE   Dump the framebuffer to FILE (PNG); implies --gdb
  --timeout SECONDS   Emulator timeout (default: 30)
  --expect TEXT       Console marker that must appear (default: "shell ready")
  --no-expect         Do not require a marker
  --i2c-regfiles      Use --i2c-dev flags instead of the board file (fallback)
  --board FILE        Board file (default: tools/emu/board/metalio-e-ink4-plus.json)
  --image FILE        Merged image output (default: os/build/<dir>/merged-binary.bin)
  --elf FILE          Application ELF for symbols (default: os/build/<dir>/mos_core.elf)
  --log FILE          Firmware console log (default: tools/emu/build/run-<stamp>.log)
  --control-port N    Control channel port, or "none" (default: 5556)
  --gdb-port N        GDB stub port (default: 3333)
  --sd-size MB        Size of a newly created SD image (default: 64)
  --reset-sd          Recreate the SD image with the metalio/e-ink tree
  --rebuild           Run `idf.py build` in the build dir first (needs ESP-IDF)
  -h, --help          Show this help

Environment:
  MOS_EMU_BOARD_DIR   Empty directory for isolated board and SD (e.g. mktemp -d)
  ESP_EMU             Path to esp-emu (default: esp-emu on PATH, ~/.local/bin)
  ESPTOOL / IDF_PY    esptool binary, or a Python that has esptool
  GDB                 riscv32-esp-elf-gdb binary (screenshots only)
  IDF_PATH            ESP-IDF checkout for --rebuild (default: ~/esp-idf)
EOF
}

say() { printf '%s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 2; }

while [ $# -gt 0 ]; do
    case $1 in
        --build-dir)    [ $# -ge 2 ] || die "--build-dir needs a value"; BUILD_DIR=$2; shift 2 ;;
        --merge-only)   MERGE_ONLY=1; shift ;;
        --screenshot)   [ $# -ge 2 ] || die "--screenshot needs a path"; SCREENSHOT=$2; shift 2 ;;
        --timeout)      [ $# -ge 2 ] || die "--timeout needs seconds"; TIMEOUT=$2; shift 2 ;;
        --expect)       [ $# -ge 2 ] || die "--expect needs text"; EXPECT=$2; shift 2 ;;
        --no-expect)    EXPECT=; shift ;;
        --i2c-regfiles) USE_REGISTERS=1; shift ;;
        --board)        [ $# -ge 2 ] || die "--board needs a path"; BOARD=$2; shift 2 ;;
        --image)        [ $# -ge 2 ] || die "--image needs a path"; IMAGE=$2; shift 2 ;;
        --elf)          [ $# -ge 2 ] || die "--elf needs a path"; ELF=$2; shift 2 ;;
        --log)          [ $# -ge 2 ] || die "--log needs a path"; LOG=$2; shift 2 ;;
        --control-port) [ $# -ge 2 ] || die "--control-port needs a value"; CONTROL_PORT=$2; shift 2 ;;
        --gdb-port)     [ $# -ge 2 ] || die "--gdb-port needs a value"; GDB_PORT=$2; shift 2 ;;
        --sd-size)      [ $# -ge 2 ] || die "--sd-size needs MB"; SD_SIZE_MB=$2; shift 2 ;;
        --reset-sd)     RESET_SD=1; shift ;;
        --rebuild)      REBUILD=1; shift ;;
        -h|--help)      usage; exit 0 ;;
        *)              die "unknown option: $1 (try --help)" ;;
    esac
done

case $TIMEOUT in
    ''|*[!0-9]*) die "--timeout must be an integer number of seconds" ;;
esac

BUILD=$ROOT/os/build/$BUILD_DIR
[ -d "$BUILD" ] || die "build directory not found: $BUILD (build core first, or pass --rebuild)"

[ -n "$IMAGE" ] || IMAGE=$BUILD/merged-binary.bin
[ -n "$ELF" ] || ELF=$BUILD/mos_core.elf
[ -n "$LOG" ] || LOG=$HERE/build/run-$(date +%Y%m%d-%H%M%S).log
TMP=$HERE/build/tmp
mkdir -p "$(dirname -- "$LOG")" "$TMP" || die "cannot create the build directory under $HERE"

# ---------------------------------------------------------------- toolchain --

find_esptool() {
    if [ -n "${ESPTOOL:-}" ]; then ESPTOOL_KIND=bin; ESPTOOL_BIN=$ESPTOOL; return 0; fi
    if command -v esptool >/dev/null 2>&1; then ESPTOOL_KIND=bin; ESPTOOL_BIN=esptool; return 0; fi
    for p in "${IDF_PY:-}" python3 "$HOME"/.espressif/python_env/*/bin/python; do
        [ -n "$p" ] || continue
        [ -x "$p" ] || continue
        if "$p" -c 'import esptool' >/dev/null 2>&1; then
            ESPTOOL_KIND=py; ESPTOOL_BIN=$p; return 0
        fi
    done
    return 1
}

run_esptool() {
    if [ "$ESPTOOL_KIND" = bin ]; then "$ESPTOOL_BIN" "$@"; else "$ESPTOOL_BIN" -m esptool "$@"; fi
}

find_emu() {
    if [ -n "${ESP_EMU:-}" ]; then ESP_EMU_BIN=$ESP_EMU; return 0; fi
    if command -v esp-emu >/dev/null 2>&1; then ESP_EMU_BIN=$(command -v esp-emu); return 0; fi
    if [ -x "$HOME/.local/bin/esp-emu" ]; then ESP_EMU_BIN=$HOME/.local/bin/esp-emu; return 0; fi
    return 1
}

find_gdb() {
    if [ -n "${GDB:-}" ]; then GDB_BIN=$GDB; return 0; fi
    if command -v riscv32-esp-elf-gdb >/dev/null 2>&1; then
        GDB_BIN=$(command -v riscv32-esp-elf-gdb); return 0
    fi
    for p in "$HOME"/.espressif/tools/riscv32-esp-elf-gdb/*/riscv32-esp-elf-gdb/bin/riscv32-esp-elf-gdb; do
        [ -x "$p" ] || continue
        GDB_BIN=$p; return 0
    done
    return 1
}

wait_port() {
    python3 - "$1" "$2" "$3" <<'PY'
import socket, sys, time
host, port, secs = sys.argv[1], int(sys.argv[2]), float(sys.argv[3])
deadline = time.time() + secs
while time.time() < deadline:
    try:
        s = socket.create_connection((host, port), timeout=0.5)
        s.close()
        sys.exit(0)
    except OSError:
        time.sleep(0.1)
sys.exit(1)
PY
}

# ------------------------------------------------------------------- stages --

rebuild() {
    command -v bash >/dev/null 2>&1 || die "--rebuild needs bash"
    idf=${IDF_PATH:-$HOME/esp-idf}
    [ -f "$idf/export.sh" ] || die "ESP-IDF not found at $idf (set IDF_PATH)"
    say "rebuilding core (idf.py -B build/$BUILD_DIR build)"
    ( cd "$ROOT/os" && bash -c '. "$1/export.sh" >/dev/null 2>&1 && exec idf.py -B "build/$2" build' _ "$idf" "$BUILD_DIR" ) \
        || die "idf.py build failed"
}

merge_image() {
    [ -f "$BUILD/flash_args" ] || die "missing $BUILD/flash_args (is $BUILD a finished build?)"
    [ -f "$BUILD/mos_core.bin" ] || die "missing $BUILD/mos_core.bin"
    if [ -f "$IMAGE" ] && [ "$IMAGE" -nt "$BUILD/mos_core.bin" ]; then return 0; fi
    find_esptool || die "no esptool found (set ESPTOOL= or IDF_PY= to a Python with esptool)"
    say "merging $BUILD -> $IMAGE"
    if grep -q '^0xf30000 ' "$BUILD/flash_args"; then
        # Four-slot layout: ESP-IDF lists mOS at the factory slot. Put it in
        # ota_0 and select that slot, as the recovery app does on a device.
        python3 - "$BUILD" "$IMAGE" <<'PY' || die "image assembly failed"
import binascii, json, struct, sys
from pathlib import Path
build, out = Path(sys.argv[1]), Path(sys.argv[2])
args = json.loads((build / "flasher_args.json").read_text())
flash = bytearray(b"\xff" * 0x1000000)
entry = struct.pack("<I20sII", 1, b"\xff" * 20, 0xFFFFFFFF, binascii.crc32(struct.pack("<I", 1), 0xFFFFFFFF))
for offset, data in ((0x2000, (build / args["bootloader"]["file"]).read_bytes()),
                     (0x8000, (build / args["partition-table"]["file"]).read_bytes()),
                     (0xD000, entry), (0x10000, (build / args["app"]["file"]).read_bytes())):
    flash[offset:offset + len(data)] = data
out.write_bytes(flash)
PY
        return 0
    fi
    if ! ( cd "$BUILD" && run_esptool --chip esp32s31 merge-bin -o "$IMAGE" @flash_args >/dev/null 2>&1 ); then
        ( cd "$BUILD" && run_esptool --chip esp32s31 merge_bin -o "$IMAGE" @flash_args >/dev/null 2>&1 ) \
            || die "esptool merge failed"
    fi
    [ -s "$IMAGE" ] || die "merged image is empty: $IMAGE"
}

ensure_sd() {
    if [ "$RESET_SD" = 1 ] && [ -f "$SD_IMAGE" ]; then rm -f "$SD_IMAGE"; fi
    if [ ! -f "$SD_IMAGE" ]; then
        command -v python3 >/dev/null 2>&1 || die "python3 needed to create the SD image"
        say "creating SD image $SD_IMAGE (${SD_SIZE_MB} MB, metalio/e-ink tree)"
        python3 "$HERE/mkfat16.py" --size-mb "$SD_SIZE_MB" "$SD_IMAGE" >/dev/null \
            || die "could not create the SD image"
    fi
}

# Boot esp-emu with the board model. Runs in the foreground, or in the
# background (EMU_PID) when a screenshot needs the GDB stub.
start_emulator() {
    background=$1
    set -- --chip esp32s31 --firmware "$IMAGE" --psram-size 16M
    [ -f "$ELF" ] && set -- "$@" --elf "$ELF"

    if [ "$USE_REGISTERS" = 1 ]; then
        # Fallback: the same devices as the board file, as command-line flags.
        set -- "$@" \
            --i2c-dev 1:0x20 \
            --i2c-dev 1:0x68 \
            --i2c-dev 1:0x38,reg=0xA3=0x64,reg=0xA6=0x01 \
            --i2c-dev 1:0x51 \
            --i2c-dev 1:0x55,reg=0x08=0x3C,reg=0x09=0x0F,reg=0x0C=0x00,reg=0x0D=0x00 \
            --i2c-dev 1:0x6B
        [ -f "$SD_IMAGE" ] && set -- "$@" --sd "$SD_IMAGE"
    else
        set -- "$@" --cosim-board "$BOARD"
    fi

    if [ -n "$CONTROL_PORT" ] && [ "$CONTROL_PORT" != none ]; then
        set -- "$@" --control-tcp "127.0.0.1:$CONTROL_PORT"
    fi

    if [ "$background" = 1 ]; then
        # Exit on its own once the refresh we screenshotted has finished, so the
        # console log is flushed before the process goes away (a SIGTERM would
        # cut the last lines).
        set -- "$@" --gdb "$GDB_PORT" --gdb-halt --exit-on "flush mode=0" --timeout "${TIMEOUT}s"
        "$ESP_EMU_BIN" "$@" >"$LOG" 2>"$LOG.emu" < /dev/null &
        EMU_PID=$!
    else
        [ -n "$EXPECT" ] && set -- "$@" --exit-on "$EXPECT"
        set -- "$@" --timeout "${TIMEOUT}s"
        "$ESP_EMU_BIN" "$@" >"$LOG" 2>"$LOG.emu" < /dev/null
        return $?
    fi
}

run_screenshot() {
    find_gdb || die "no riscv32-esp-elf-gdb found (set GDB=...)"
    [ -f "$ELF" ] || die "screenshot needs the application ELF (missing $ELF)"
    [ -f "$HERE/screenshot.gdb" ] || die "missing $HERE/screenshot.gdb"
    command -v python3 >/dev/null 2>&1 || die "python3 needed to write the PNG"

    fb=$TMP/fb.bin
    cmd=$TMP/screenshot-$GDB_PORT.gdb
    rm -f "$fb" "$cmd"
    mkdir -p "$(dirname -- "$SCREENSHOT")" || die "cannot create $(dirname -- "$SCREENSHOT")"

    say "booting $IMAGE (gdb :$GDB_PORT, screenshot -> $SCREENSHOT)"
    start_emulator 1

    if ! wait_port 127.0.0.1 "$GDB_PORT" 30; then
        kill -TERM "$EMU_PID" 2>/dev/null
        die "the GDB stub never came up on :$GDB_PORT"
    fi

    sed -e "s|@ELF@|$ELF|g" \
        -e "s|@PORT@|$GDB_PORT|g" \
        -e "s|@OUT@|$fb|g" \
        -e "s|@BYTES@|$FB_BYTES|g" \
        "$HERE/screenshot.gdb" > "$cmd"

    if command -v timeout >/dev/null 2>&1; then
        timeout $((TIMEOUT + 30)) "$GDB_BIN" -q -batch -x "$cmd" >"$LOG.gdb" 2>&1
    else
        "$GDB_BIN" -q -batch -x "$cmd" >"$LOG.gdb" 2>&1
    fi
    gdb_rc=$?

    # Give the board time to finish the refresh and exit cleanly, then insist.
    n=0
    while [ "$n" -lt 100 ] && kill -0 "$EMU_PID" 2>/dev/null; do
        sleep 0.1
        n=$((n + 1))
    done
    kill -TERM "$EMU_PID" 2>/dev/null
    wait "$EMU_PID" 2>/dev/null
    EMU_PID=

    [ -s "$fb" ] || { tail -20 "$LOG.gdb" >&2; die "the framebuffer dump is empty (see $LOG.gdb)"; }
    python3 "$HERE/fb2png.py" --width "$FB_WIDTH" --height "$FB_HEIGHT" --stride "$FB_STRIDE" \
        "$fb" "$SCREENSHOT" || die "could not write $SCREENSHOT"
    rm -f "$fb" "$cmd"
    [ "$gdb_rc" -eq 0 ] || say "note: gdb exited $gdb_rc (the dump was still used)"
}

run_normal() {
    say "booting $IMAGE (timeout ${TIMEOUT}s)"
    start_emulator 0
    EMU_RC=$?
    [ "$EMU_RC" -eq 0 ] || say "note: esp-emu exited $EMU_RC"
}

# --------------------------------------------------------------------- main --

if ! find_emu; then
    die "esp-emu not found (install it, or set ESP_EMU=/path/to/esp-emu)"
fi

say "build dir : $BUILD"
if [ "$USE_REGISTERS" = 1 ]; then
    say "board     : i2c-regfiles fallback"
else
    say "board     : $BOARD"
fi

[ "$REBUILD" = 1 ] && rebuild
merge_image
say "image     : $IMAGE ($(wc -c < "$IMAGE" | tr -d ' ') bytes)"

if [ "$MERGE_ONLY" = 1 ]; then
    say "merge-only: done"
    exit 0
fi

ensure_sd

if [ -n "$SCREENSHOT" ]; then
    run_screenshot
else
    run_normal
fi

# -------------------------------------------------------------------- checks --

fail=0
if [ "${EMU_RC:-0}" -ne 0 ]; then
    say "emulator  : exited $EMU_RC"
    fail=1
fi
if [ -n "$EXPECT" ]; then
    if grep -qF -- "$EXPECT" "$LOG" 2>/dev/null; then
        say "marker    : found \"$EXPECT\""
    else
        say "marker    : MISSING \"$EXPECT\""
        fail=1
    fi
fi

if [ -n "$SCREENSHOT" ]; then
    if [ -s "$SCREENSHOT" ]; then
        say "screenshot: $SCREENSHOT ($(wc -c < "$SCREENSHOT" | tr -d ' ') bytes)"
    else
        say "screenshot: MISSING $SCREENSHOT"
        fail=1
    fi
fi

say "log       : $LOG"
say "emulator  : $LOG.emu"

if [ "$fail" -ne 0 ]; then
    say "--- console tail ---"
    tail -25 "$LOG" 2>/dev/null
    say "--- emulator log tail ---"
    tail -10 "$LOG.emu" 2>/dev/null
    say "result    : FAILED"
    exit 1
fi

say "result    : ok"
exit 0
