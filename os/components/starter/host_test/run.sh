#!/usr/bin/env bash
# Host tests for the starter completion decisions (run on Linux; no ESP-IDF).
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
starter="$(cd "$here/.." && pwd)"
work="$(mktemp -d /tmp/mos-starter-test.XXXXXX)"
trap 'rm -rf "$work"' EXIT

cc -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I"$starter" \
    "$starter/starter_complete.c" "$here/test_starter_complete.c" \
    -o "$work/starter_tests"
"$work/starter_tests" "$work"
echo "starter completion host tests: OK"
