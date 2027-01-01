#!/usr/bin/env bash
# Host tests for services/cellular (run on any PC; no ESP-IDF).
# Covers the wire frame header and the pure lifecycle/retry policy; modem
# bring-up needs the device + SIM.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
work="${WORK:-$(mktemp -d /tmp/mos-cell-test.XXXXXX)}"
cc_bin="${CC:-cc}"
cxx_bin="${CXX:-g++}"

"$cc_bin" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I"$here/.." -I"$here/../include" \
    -c "$here/../mos_cell_policy.c" -o "$work/mos_cell_policy.o"

"$cxx_bin" -std=gnu++17 -O1 -g -Wall -Wextra -Werror \
    "$here/test_frames.cc" \
    -o "$work/cell_tests"

"$cxx_bin" -std=gnu++17 -O1 -g -Wall -Wextra -Werror \
    -I"$here/../include" \
    "$here/test_policy.cc" "$work/mos_cell_policy.o" \
    -o "$work/cell_policy_tests"

"$work/cell_tests"
"$work/cell_policy_tests"
echo "host tests: OK ($work)"

"$cxx_bin" -std=gnu++17 -O1 -g -Wall -Wextra -Werror \
    -I"$here/../include" "$here/test_link_eligibility.cc" "$work/mos_cell_policy.o" \
    -o "$work/cell_link_tests"
"$work/cell_link_tests"
