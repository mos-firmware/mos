#!/bin/sh
# P3-12 native Reader -> installed Flashcards 0.3 emulator acceptance run.
#
# Builds nothing and flashes nothing. Requires a core build made with
#   -DMOS_READER_FLASHCARDS_AUTOTEST=ON
# and a packed real Flashcards 0.3 .mospkg. Creates an isolated board directory
# with a fresh FAT16 card carrying that package, then runs tools/emu/run.sh.
set -u

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../../.." && pwd)

BUILD_DIR=
PKG="${MOS_APPS_DIR:-$ROOT/../mos-apps/apps}/flashcards/flashcards.mospkg"
TIMEOUT=90
WORK=
LOG=

usage() {
    cat <<'EOF'
Usage: sh tools/emu/reader_flashcards/run.sh --build-dir DIR [options]

Options:
  --build-dir DIR   Core build under os/build/ built with -DMOS_READER_FLASHCARDS_AUTOTEST=ON
  --mospkg FILE     Real Flashcards 0.3 .mospkg (default: apps/flashcards/flashcards.mospkg)
  --timeout SEC     Emulator timeout seconds (default: 90)
  --work-dir DIR    Fresh/empty directory for board, tree and log (default: mktemp -d)
  --log FILE        Firmware console log path (default: <work>/firmware.log)
  -h, --help        Show this help
EOF
}

die() { printf 'error: %s\n' "$*" >&2; exit 2; }

while [ $# -gt 0 ]; do
    case $1 in
        --build-dir) [ $# -ge 2 ] || die "--build-dir needs a value"; BUILD_DIR=$2; shift 2 ;;
        --mospkg)    [ $# -ge 2 ] || die "--mospkg needs a value"; PKG=$2; shift 2 ;;
        --timeout)   [ $# -ge 2 ] || die "--timeout needs a value"; TIMEOUT=$2; shift 2 ;;
        --work-dir)  [ $# -ge 2 ] || die "--work-dir needs a value"; WORK=$2; shift 2 ;;
        --log)       [ $# -ge 2 ] || die "--log needs a value"; LOG=$2; shift 2 ;;
        -h|--help)   usage; exit 0 ;;
        *)           die "unknown option: $1 (try --help)" ;;
    esac
done

[ -n "$BUILD_DIR" ] || die "--build-dir is required"
case $TIMEOUT in ''|*[!0-9]*) die "--timeout must be an integer" ;; esac
[ -f "$PKG" ] || die "Flashcards package not found: $PKG (pass --mospkg; build/pack on Linux first)"
command -v python3 >/dev/null 2>&1 || die "python3 is required"

if [ -z "$WORK" ]; then
    WORK=$(mktemp -d "${TMPDIR:-/tmp}/mos-rf-p312.XXXXXX") || die "mktemp failed"
fi
mkdir -p "$WORK/board" "$WORK/tree" || die "cannot create work dir $WORK"
[ -n "$LOG" ] || LOG="$WORK/firmware.log"

python3 "$HERE/make_sd.py" --mospkg "$PKG" --tree "$WORK/tree" \
    --sd "$WORK/board/sd.img" || die "SD provisioning failed"

printf 'work dir  : %s\n' "$WORK"
printf 'package   : %s\n' "$PKG"
printf 'firmware  : %s\n' "$LOG"

MOS_EMU_BOARD_DIR="$WORK/board" sh "$ROOT/tools/emu/run.sh" \
    --build-dir "$BUILD_DIR" \
    --timeout "$TIMEOUT" \
    --control-port none \
    --expect "operation=reader_flashcards stage=emu_journey result=PASS" \
    --log "$LOG"
rc=$?
if [ "$rc" -eq 0 ]; then
    printf 'P3-12 journey: PASS\n'
else
    printf 'P3-12 journey: FAILED (rc=%d); inspect %s\n' "$rc" "$LOG" >&2
fi
exit "$rc"
