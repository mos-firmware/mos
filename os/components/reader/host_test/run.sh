#!/usr/bin/env bash
# Host tests for the native Reader helpers and the P2-11b Web HTML parser.
# Run on Linux (or any host with cc): bash os/components/reader/host_test/run.sh
# The parser is pure C; its URL cases call the real shared
# mos_net_fetch_resolve_link() from the host-testable services/net modules.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
reader="$(cd "$here/.." && pwd)"
root="$(cd "$reader/../../.." && pwd)"
work="${WORK:-$(mktemp -d /tmp/mos-reader-test.XXXXXX)}"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I "$root/os/interfaces" \
    "$reader/reader_selection.c" "$here/test_reader_selection.c" \
    -o "$work/test_reader_selection"
"$work/test_reader_selection"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I "$root/os/interfaces" \
    "$reader/reader_selection.c" "$here/test_reader_selection_join.c" \
    -o "$work/test_reader_selection_join"
"$work/test_reader_selection_join"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I "$reader/include" -I "$root/services/net/include" -I "$root/services/net" \
    "$reader/web_html_parser.c" \
    "$root/services/net/mos_net_url.c" \
    "$root/services/net/mos_net_cookie.c" \
    "$root/services/net/mos_net_fetch_policy.c" \
    "$root/services/net/mos_net_fetch_core.c" \
    "$here/test_web_html_parser.c" \
    -o "$work/test_web_html_parser"
"$work/test_web_html_parser"

echo "reader host tests: OK ($work)"
