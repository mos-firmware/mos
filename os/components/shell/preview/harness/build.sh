#!/usr/bin/env bash
# Build and run the shell preview harness. Run on Linux where the
# core's managed LVGL checkout lives.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
build="${BUILD_DIR:-/tmp/mos-preview-w36/build}"
out="${OUT_DIR:-/tmp/mos-preview-w36/out}"
root="$(cd "$here/../../../../.." && pwd)"
lvgl="${MOS_LVGL_DIR:-$root/os/managed_components/lvgl__lvgl}"

cmake -S "$here" -B "$build" -DMOS_LVGL_DIR="$lvgl"
cmake --build "$build" -j "${JOBS:-8}"

mkdir -p "$out"

# Pack-time icon artwork for the tiles: convert every apps/*/icon.png with the
# same mospkg.py code `pack` uses, and stage <id>/icon.mosic where the stub
# mos_app_root_path() points. The contact sheet is a reviewable PNG of the
# 80x80 1-bit result.
python3 "$root/tools/mospkg/test_icons.py" \
    --apps "${MOS_APPS_DIR:-$root/../mos-apps/apps}" --stage "$out/apps" --sheet "$out/app-icons.png"
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" icons
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" gesture
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" wifi
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" bluetooth
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" manager
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" firmware
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" fwroles
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" transfer
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" camera
"$build/preview" "$out" web
"$build/preview" "$out" reader-follow
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" side
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" power
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" power-hold
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" power-battery
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" power-light
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" branding
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" addapp
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" nowplaying
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" all
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" recent
MOS_PREVIEW_APPS_ROOT="$out/apps" "$build/preview" "$out" reading
"$build/preview" "$out" empty

printf 'PNGs in %s\n' "$out"
