#!/usr/bin/env bash
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
web="$(cd "$here/.." && pwd)"
root="$(cd "$web/../../.." && pwd)"
work="${WORK:-$(mktemp -d /tmp/mos-web-test.XXXXXX)}"

"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -I "$web/include" -I "$root/os/components/reader/include" \
    -I "$root/services/net/include" -I "$root/services/net" \
    "$web/mos_web.c" \
    "$root/os/components/reader/web_html_parser.c" \
    "$root/services/net/mos_net_url.c" \
    "$root/services/net/mos_net_cookie.c" \
    "$root/services/net/mos_net_fetch_policy.c" \
    "$root/services/net/mos_net_fetch_core.c" \
    "$here/test_mos_web.c" \
    -o "$work/test_mos_web"
"$work/test_mos_web"

echo "web host tests: OK ($work)"