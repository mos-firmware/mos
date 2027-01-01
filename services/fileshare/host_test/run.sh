#!/usr/bin/env bash
# Host tests for services/fileshare (run on Linux; no ESP-IDF needed).
# Covers the pure path/JSON helpers only; the HTTP surface needs the device.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
src="$(cd "$here/.." && pwd)"
work="${WORK:-$(mktemp -d /tmp/mos-fileshare-test.XXXXXX)}"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I"$src" \
    "$src/fileshare_path.c" \
    "$here/test_path.c" \
    -o "$work/path_tests"

"$work/path_tests"
echo "host tests: OK ($work)"
