#!/usr/bin/env bash
# Host tests for services/dictionary (run on Linux; no ESP-IDF needed).
# Uses the real supplied seed.mosdict path and system zlib/pthreads.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
src="$(cd "$here/.." && pwd)"
repo="$(cd "$src/../.." && pwd)"
seed="$src/data/seed.mosdict"
work="${WORK:-$(mktemp -d /tmp/mos-dictionary-test.XXXXXX)}"

if [ ! -f "$seed" ]; then
    echo "missing seed data: $seed" >&2
    exit 1
fi
mkdir -p "$work"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -DMOS_DICTIONARY_HOST=1 \
    -I"$src" -I"$repo/os/interfaces" \
    "$src/dictionary_format.c" \
    "$src/mos_dictionary.c" \
    "$here/test_dictionary.c" \
    -lz -pthread -o "$work/dictionary_tests"

if [ "${1:-}" = "--bench" ]; then
    "$work/dictionary_tests" --bench "$seed" "${2:-200}"
else
    "$work/dictionary_tests" "$seed" "$work"
fi
echo "host tests: OK ($work)"
