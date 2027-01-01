#!/usr/bin/env bash
# Run on Linux, in the isolated checkout prepared per README.md.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
checkout="${1:-$HOME/mos-hosted/crosspoint-ea534874}"
python3 "$root/tools/firmware/prepare_crosspoint_host.py" "$checkout"
python3 "$root/tools/firmware/test_reader_menu.py" "$checkout"
pio="${PIO:-$HOME/mos-hosted/pio-venv/bin/pio}"
# The S31's IDF 6.1 package must not replace the existing S3/C3 packages.
export PLATFORMIO_CORE_DIR="${MOS_S31_PIO_CORE:-$HOME/mos-hosted/pio-s31}"
if [[ -x "$HOME/mos-hosted/tools/rsvg/usr/bin/rsvg-convert" ]]; then
    export PATH="$HOME/mos-hosted/tools/rsvg/usr/bin:$PATH"
fi
"$pio" run --project-dir "$checkout" -e metalio_eink4_plus
image="$checkout/.pio/build/metalio_eink4_plus/firmware.bin"
bash "$root/os/components/firmware/host_test/run.sh" --inspect "$image"
python3 - "$image" "$checkout/platformio.ini" <<'PY'
import configparser, hashlib, json, sys
from pathlib import Path
image = Path(sys.argv[1])
config = configparser.ConfigParser(interpolation=None)
config.read(sys.argv[2])
port_format = json.loads((image.parents[3] / '.mos-host-port.json').read_text())['format']
tag = config['crosspoint']['version'] + '+ea534874.mos' + str(port_format)
assert len(tag) <= 32
data = image.read_bytes()
Path(str(image) + '.txt').write_text(f'{tag}\n{len(data)}\n{hashlib.sha256(data).hexdigest()}\n')
print('Version sidecar:', str(image) + '.txt', tag)
PY
sha256sum "$image" "$checkout/.pio/build/metalio_eink4_plus/bootloader.bin"
