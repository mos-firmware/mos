#!/usr/bin/env bash
# Host tests for os/components/runtime (run on Linux; no ESP-IDF needed).
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
rt="$(cd "$here/.." && pwd)"
repo="$(cd "$rt/../../.." && pwd)"
work="${WORK:-$(mktemp -d /tmp/mos-runtime-test.XXXXXX)}"
rm -rf "$work"
mkdir -p "$work/app" "$work/sd"

fixture_elf="$work/app/app.elf"
hello_elf=""
gcc_riscv="$(ls -d "$HOME"/.espressif/tools/riscv32-esp-elf/*/riscv32-esp-elf/bin/riscv32-esp-elf-gcc 2>/dev/null | head -n 1 || true)"
if [ -n "$gcc_riscv" ]; then
    if "$gcc_riscv" -mabi=ilp32f \
        -march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_xesploop_xespv \
        -nostdlib -nostartfiles -ffreestanding -fPIC -shared -fvisibility=hidden \
        -Os -I"$repo/sdk/include" \
        -Wl,--gc-sections,-e,mos_app_main,--strip-all \
        -o "$work/hello.elf" "$repo/sdk/samples/hello/hello.c" >/dev/null 2>&1; then
        hello_elf="$work/hello.elf"
        cp "$hello_elf" "$fixture_elf"
        echo "built $hello_elf with $gcc_riscv"
    elif "$gcc_riscv" -mabi=ilp32f \
        -march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_xesploop_xespv \
        -nostdlib -nostartfiles -ffreestanding -fPIC -shared -fvisibility=hidden \
        -Os -Wl,--gc-sections,-e,mos_app_main,--strip-all \
        -o "$work/hello.elf" "$here/fixture_app.c" >/dev/null 2>&1; then
        hello_elf="$work/hello.elf"
        cp "$hello_elf" "$fixture_elf"
        echo "hello sample did not build; using host_test/fixture_app.c"
    else
        echo "note: could not build a RISC-V fixture; using a fake entry" >&2
    fi
else
    echo "note: riscv32-esp-elf-gcc not found; ELF loader test skipped" >&2
fi
if [ -z "$hello_elf" ]; then
    printf '\177ELF\001\001\001' > "$fixture_elf"
    head -c 249 /dev/zero >> "$fixture_elf"
fi

cat > "$work/app/manifest.json" <<'JSON'
{
  "id": "hello",
  "name": "你好",
  "nameEn": "Hello",
  "version": "0.1.0",
  "abiVersion": 2,
  "entry": "app.elf",
  "permissions": ["shared-storage"],
  "minFirmware": "0.1.0"
}
JSON

# Pack with a local script: tools/mospkg/mospkg.py is owned by W4 and changes
# under us during integration; the device-side installer is what is under test.
python3 - "$work/app" "$work/hello.mospkg" <<'PY'
import hashlib
import json
import os
import sys
import zipfile

app_dir, output = sys.argv[1], sys.argv[2]
entry = "app.elf"
data = open(os.path.join(app_dir, entry), "rb").read()
with open(os.path.join(app_dir, "manifest.json"), encoding="utf-8") as handle:
    manifest = json.load(handle)
manifest["size"] = len(data)
manifest["sha256"] = hashlib.sha256(data).hexdigest()
manifest.setdefault("permissions", [])
manifest.setdefault("assets", "assets")
with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED) as archive:
    archive.writestr("manifest.json", json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")
    archive.writestr(entry, data)
PY
cp "$work/hello.mospkg" "$work/sd/"

python3 - "$work/hello.mospkg" "$work/badsha.mospkg" <<'PY'
import json
import sys
import zipfile

source, target = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(source) as archive:
    with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED) as out:
        for item in archive.infolist():
            data = archive.read(item.filename)
            if item.filename == "manifest.json":
                manifest = json.loads(data)
                manifest["sha256"] = "0" * 64
                data = json.dumps(manifest).encode()
            out.writestr(item, data)
PY
cp "$work/badsha.mospkg" "$work/sd/"

cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -DMOS_RT_HOST -pthread \
    -I"$here/stub" -I"$rt" -I"$repo/os/interfaces" -I"$repo/sdk/include" \
    "$rt/mos_json.c" "$rt/mos_zip.c" "$rt/mos_manifest.c" "$rt/mos_hash.c" \
    "$rt/mos_paths.c" "$rt/mos_pkg.c" "$rt/mos_catalog.c" "$rt/mos_registry.c" "$rt/mos_elf.c" \
    "$rt/mos_netpolicy.c" "$rt/mos_redact.c" "$rt/mos_abi.c" \
    "$rt/mos_storage_replace.c" \
    "$rt/mos_reading_context.c" "$rt/mos_intents.c" \
    "$here/mos_audio_mock.c" \
    "$here/mos_platform_host.c" "$here/mos_abi_stubs.c" "$here/test_main.c" \
    "$here/test_storage_replace.c" \
    "$here/test_reading_context.c" "$here/test_intents.c" \
    -Wl,--wrap=rename -Wl,--wrap=unlink -lz -o "$work/runtime_tests"

if [ -n "$hello_elf" ]; then
    "$work/runtime_tests" "$work/hello.mospkg" "$work/badsha.mospkg" "$work/sd" "$hello_elf"
else
    "$work/runtime_tests" "$work/hello.mospkg" "$work/badsha.mospkg" "$work/sd"
fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -I"$rt"     "$rt/mos_update_core.c" "$here/test_update_core.c" -o "$work/update_core_tests"
"$work/update_core_tests"

cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -DMOS_RT_HOST -ffunction-sections -fdata-sections \
    -I"$here/stub" -I"$rt" -I"$repo/os/interfaces" -I"$repo/sdk/include" \
    "$here/test_update_ranges.c" "$rt/mos_hash.c" -Wl,--gc-sections -o "$work/update_range_tests"
"$work/update_range_tests" "$work/sd"

echo "host tests: OK ($work)"
