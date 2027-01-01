#!/usr/bin/env bash
# Linux only. Isolated config: never rewrites os/sdkconfig.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$root"
bash os/components/firmware/host_test/run.sh
python3 tools/firmware/test_client_guard.py
command -v idf.py >/dev/null || source "${IDF_PATH:-$HOME/esp-idf}/export.sh" >/dev/null
mkdir -p os/build/firmware-host
cd os
build_host() {
    idf.py -B build/firmware-host -DSDKCONFIG=build/firmware-host/sdkconfig \
        -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.470;sdkconfig.host" \
        -DMOS_WIFI_ONLY=OFF \
        -DMOS_MINIMAL=ON -DMOS_FIRMWARE_HOST=ON -DMOS_FONTS_ON_SD=OFF \
        -DMOS_READER_AUTOTEST="$1" -DMOS_APP_SWEEP="$1" build
}
if [[ "${1:-}" == --regression ]]; then
    build_host ON
    cd "$root"
    MOS_EMU_BOARD_DIR="$(mktemp -d /tmp/mos-fw-reader.XXXXXX)" \
        bash tools/emu/run.sh --build-dir firmware-host --timeout 60 --expect reader_suite=PASS
    cd os
fi
build_host OFF
if [[ "${1:-}" == --regression ]]; then
    cd "$root"
    MOS_EMU_BOARD_DIR="$(mktemp -d /tmp/mos-fw-release.XXXXXX)" \
        bash tools/emu/run.sh --build-dir firmware-host --timeout 55
    bash os/components/firmware/host_test/run.sh --inspect os/build/firmware-host/mos_core.bin
    python3 tools/firmware/plan_host_migration.py os/build/firmware-host
fi
