#!/usr/bin/env bash
# Host tests for services/net (run on Linux; no ESP-IDF needed).
# Covers the pure logic only: header-blob parsing, URL parsing/policy, log
# redaction, interface/mode selection policy, and the P2-11a Web fetch policy
# (URL resolution, Content-Type/status classification, session cookie jar,
# redirect/cap/cancel engine with a fake transport). The radio and TLS paths
# need the device.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
net="$(cd "$here/.." && pwd)"
work="${WORK:-$(mktemp -d /tmp/mos-net-test.XXXXXX)}"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I"$net/include" -I"$net" -I"$net/../cellular/include" \
    "$net/mos_net_url.c" "$net/mos_net_redact.c" "$net/mos_net_scan.c" \
    "$net/mos_net_route_policy.c" \
    "$here/test_net.c" \
    -o "$work/net_tests"

"$work/net_tests"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I"$net/include" -I"$net" \
    "$net/mos_net_url.c" "$net/mos_net_cookie.c" "$net/mos_net_fetch_policy.c" \
    "$net/mos_net_fetch_core.c" "$here/test_web_fetch.c" \
    -o "$work/web_fetch_tests"

"$work/web_fetch_tests"
echo "host tests: OK ($work)"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I"$net/include" -I"$net" -I"$net/../cellular/include" \
    "$net/mos_net_route_policy.c" "$here/test_hardware_mode.c" -o "$work/mode_tests"
"$work/mode_tests"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I"$net/include" -I"$net" -I"$net/../../os/components/runtime" \
    "$net/mos_net_creds.c" "$here/test_creds.c" -o "$work/creds"
"$work/creds"
