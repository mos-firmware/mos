#!/usr/bin/env bash
# Build site_test with ASan/UBSan against the engine sources and run it on
# the given HTML files. Usage: ./run.sh page.html [...]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
eng="$here/../.."
out="${BUILD_DIR:-/tmp/mos-web-site-test}"
mkdir -p "$out"
cc -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra \
   -I"$eng/include" -I"$eng/mos" \
   "$here/site_test.c" "$eng/mos/mos_web_site.c" \
   "$eng/src/engine/html_parser.c" "$eng/src/engine/css_parser.c" "$eng/src/engine/dom.c" \
   "$eng/platform/platform.c" -o "$out/site_test"
"$out/site_test" "$@"
