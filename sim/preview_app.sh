#!/bin/sh
# Render one app to PNG files on a PC. No device or ESP-IDF needed.
#
#   sim/preview_app.sh <app folder> [script]
#
# Without a script it draws the first screen only. Scripts are explained in
# sim/README.md; the apps in mos-apps keep theirs in preview/*.script.
# Frames go to sim/build/frames, or to $MOS_SIM_FRAMES.
# Needs cmake, a C compiler and LVGL 9.5 (see MOS_LVGL in sim/run.sh).
set -eu

[ $# -ge 1 ] && [ -f "$1/app.c" ] || { sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'; exit 1; }
sim_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
app=$(CDPATH= cd -- "$1" && pwd)
id=$(basename -- "$app")
script=${2:-}
frames=${MOS_SIM_FRAMES:-$sim_dir/build/frames}
data=${MOS_SIM_DATA:-$sim_dir/build/data}

"$sim_dir/run.sh" home >/dev/null    # builds the simulator the first time
mkdir -p "$frames" "$data" "$sim_dir/build/apps"
so="$sim_dir/build/apps/$id.so"
"${CC:-cc}" -shared -fPIC -O1 -g -I "$sim_dir/../sdk/include" "$app"/*.c -o "$so"
set -- --app "$so" --out "$frames" --prefix "$id" --app-id "$id" --data "$data" --shot "$id-start"
[ -z "$script" ] || set -- "$@" --script "$script"
"$sim_dir/build/mos_sim" "$@"
echo "frames: $frames/$id-*.png"
