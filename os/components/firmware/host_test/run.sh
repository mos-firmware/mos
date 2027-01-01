#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
build="$(mktemp -d /tmp/mos-firmware-test.XXXXXX)"
mkdir -p "$build/include/freertos" "$build/include/psa"
for name in esp_app_desc.h esp_ota_ops.h esp_system.h esp_image_format.h esp_log.h nvs.h freertos/FreeRTOS.h freertos/task.h psa/crypto.h; do
    printf '#include "test_idf.h"\n' > "$build/include/$name"
done
cc -std=c11 -D_POSIX_C_SOURCE=200809L -DESP_PLATFORM -DMOS_FIRMWARE_HOST -DMOS_RT_HOST \
    -DMOS_FW_SD_ROOT="\"$build/sd\"" -Wall -Wextra -Werror \
    -I"$build/include" -I"$here/stubs" -I"$here/.." \
    -I"$root/interfaces" -I"$root/../sdk/include" -I"$root/components/runtime" \
    "$here/test_firmware.c" "$here/../firmware_core.c" "$root/components/runtime/mos_hash.c" -o "$build/test"
"$build/test" "$@"
