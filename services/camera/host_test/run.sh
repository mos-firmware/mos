#!/usr/bin/env bash
# Host tests for services/camera (run on Linux; no ESP-IDF needed).
# Covers the pure image/document pipeline. Capture, SD and LVGL need the device.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
src="$(cd "$here/.." && pwd)"
work="${WORK:-$(mktemp -d /tmp/mos-camera-test.XXXXXX)}"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"$src" \
    "$src/camera_image.c" \
    "$here/test_image.c" \
    -o "$work/image_tests"

"$work/image_tests"
echo "host tests: OK ($work)"
