#!/bin/sh
# Build the Mos desktop simulator and render review frames to PNG.
#
#   sim/run.sh                  # home screen + every sample
#   sim/run.sh home             # mock home screen only
#   sim/run.sh hello            # one sample from sdk/samples
#   sim/run.sh --rebuild         # wipe and rebuild the simulator first
#
# Environment
#   MOS_LVGL        path to an LVGL 9.5 checkout (default: os/managed_components/
#                   lvgl__lvgl, else $HOME/lvgl)
#   MOS_SIM_FRAMES  output directory (default: sim/build/frames)
#   MOS_SIM_DATA    app storage root (default: sim/build/data)
#   CC              host C compiler (default: cc)
#
# Runs on Linux with cmake, gcc and LVGL sources; nothing is fetched.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_dir=$(dirname -- "$script_dir")
build_dir="$script_dir/build"
frames_dir="${MOS_SIM_FRAMES:-$build_dir/frames}"
data_dir="${MOS_SIM_DATA:-$build_dir/data}"
apps_dir="$build_dir/apps"
cc="${CC:-cc}"

rebuild=0
want_home=0
samples=""
while [ $# -gt 0 ]; do
    case "$1" in
        --rebuild) rebuild=1; shift ;;
        --frames) frames_dir="$2"; shift 2 ;;
        home) want_home=1; shift ;;
        -h|--help) sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*) printf 'run.sh: unknown option %s\n' "$1" >&2; exit 1 ;;
        *) samples="$samples $1"; shift ;;
    esac
done

lvgl_dir="${MOS_LVGL:-}"
if [ -z "$lvgl_dir" ]; then
    for candidate in "$repo_dir/os/managed_components/lvgl__lvgl" "$repo_dir/vendor/managed_components/lvgl__lvgl" "$repo_dir/managed_components/lvgl__lvgl" "$HOME/lvgl"; do
        if [ -f "$candidate/lvgl.h" ]; then
            lvgl_dir="$candidate"
            break
        fi
    done
fi
[ -n "$lvgl_dir" ] && [ -f "$lvgl_dir/lvgl.h" ] || {
    printf 'run.sh: LVGL 9.5 not found\n' >&2
    printf '  looked at: os|vendor|root managed_components/lvgl__lvgl, $HOME/lvgl\n' "$repo_dir" >&2
    printf '  set MOS_LVGL=/path/to/lvgl (git clone -b v9.5.0 https://github.com/lvgl/lvgl)\n' >&2
    exit 1
}

jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)

if [ "$rebuild" = 1 ]; then
    rm -rf "$build_dir"
fi
mkdir -p "$build_dir" "$frames_dir" "$data_dir" "$apps_dir"

if [ ! -f "$build_dir/CMakeCache.txt" ]; then
    printf '== configure (%s)\n' "$(basename -- "$lvgl_dir")"
    cmake -S "$script_dir" -B "$build_dir" \
        -DMOS_LVGL_DIR="$lvgl_dir" \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null
fi
printf '== build simulator\n'
cmake --build "$build_dir" -j"$jobs" --target mos_sim

sim="$build_dir/mos_sim"
[ -x "$sim" ] || { printf 'run.sh: %s missing\n' "$sim" >&2; exit 1; }

# --- samples: host .so from the same sources the device ELF uses --------------
build_app() {
    name=$1
    dir="$repo_dir/sdk/samples/$name"
    [ -d "$dir" ] || { printf 'run.sh: no sample %s\n' "$name" >&2; return 1; }
    out="$apps_dir/$name.so"
    set -- "$dir"/*.c
    [ -f "$1" ] || { printf 'run.sh: no sources in %s\n' "$dir" >&2; return 1; }
    printf '== app %s\n' "$name"
    # shellcheck disable=SC2086
    "$cc" -shared -fPIC -O1 -g -Wall -Wextra -I"$repo_dir/sdk/include" "$@" -o "$out"
    printf '%s\n' "$out"
}

run_app() {
    name=$1
    script="$script_dir/scripts/$name.script"
    set -- --app "$apps_dir/$name.so" --out "$frames_dir" --prefix "$name" \
        --app-id "$name" --data "$data_dir"
    if [ -f "$script" ]; then
        set -- "$@" --script "$script"
    fi
    "$sim" "$@"
}

all=0
if [ -z "$samples" ] && [ "$want_home" = 0 ]; then
    want_home=1
    all=1
fi

if [ "$want_home" = 1 ]; then
    "$sim" --home --out "$frames_dir" --prefix home
fi

if [ "$all" = 1 ]; then
    for dir in "$repo_dir"/sdk/samples/*/; do
        [ -d "$dir" ] || continue
        samples="$samples $(basename -- "$dir")"
    done
fi

for name in $samples; do
    build_app "$name" >/dev/null
    run_app "$name"
done
