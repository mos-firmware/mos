#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
src="$(cd "$here/.." && pwd)"
work="${WORK:-$(mktemp -d /tmp/mos-qr-test.XXXXXX)}"
flags=(-std=gnu11 -O1 -g -Wall -Wextra -Werror
       -fsanitize=address,undefined -fno-omit-frame-pointer -DQUIRC_MAX_REGIONS=4096)
for file in "$src"/third_party/quirc/lib/*.c; do
    "${CC:-cc}" "${flags[@]}" -Wno-unused-parameter -Wno-sign-compare \
        -c "$file" -o "$work/$(basename "$file" .c).o"
done
"${CC:-cc}" "${flags[@]}" -I"$src" "$src/camera_qr.c" \
    "$here/test_qr.c" "$work"/*.o -lm -o "$work/qr_tests"
"$work/qr_tests"
