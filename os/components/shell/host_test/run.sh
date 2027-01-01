#!/usr/bin/env bash
# Host test for the USB cable command parser. Needs only a C compiler.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
"${CC:-cc}" -std=gnu11 -g -Wall -Wextra -Werror -I"$here/.." "$here/test_cable_line.c" -o "$work/t"
"$work/t"
