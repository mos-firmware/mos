#!/usr/bin/env bash
# Host tests for os/components/services (run on Linux; no ESP-IDF needed).
# Covers the pure logic: key validation / NVS key mapping, settings
# round-trips with a file-backed fake NVS, integer conversion and civil-time
# formatting. Real NVS, the PCF8563 and SNTP need the device; see README.md.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
svc="$(cd "$here/.." && pwd)"
work="${WORK:-$(mktemp -d /tmp/mos-services-test.XXXXXX)}"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I"$svc" \
    "$svc/mos_settings_store.c" "$svc/mos_time_core.c" \
    "$here/test_services.c" \
    -o "$work/services_tests"

"$work/services_tests" "$work/nvs_persistence.txt"

# P1-09: shared pure local-date/time snapshot builder (appended; core untouched).
"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I"$svc" -I"$svc/../../interfaces" -I"$svc/../../../sdk/include" \
    "$svc/mos_time_core.c" "$svc/mos_time_snapshot.c" \
    "$here/test_time_snapshot.c" \
    -o "$work/time_snapshot_tests"
"$work/time_snapshot_tests"
echo "host tests: OK ($work)"
