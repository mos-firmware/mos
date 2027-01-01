#!/usr/bin/env python3
"""Pack the app packages shipped in the repo into one starter blob.

The firmware embeds this at build time and, on the first boot of a device with
no apps installed, writes the packages to the card and installs them. It is the
"factory apps" path for a device that has no store yet.

Container (little endian), repeated until the end:
    u16 name_len, name bytes, u32 size, size bytes

    python3 make_pack.py --apps ../../apps --out starter.pack
"""

import argparse
import io
import struct
import sys
import zipfile
from pathlib import Path


def package_has_icon(data: bytes) -> bool:
    try:
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            names = set(archive.namelist())
    except zipfile.BadZipFile:
        return False
    return "assets/icon.mosic" in names or "icon.mosic" in names


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--minimal", action="store_true")
    parser.add_argument("--apps", required=True, help="apps directory to scan")
    parser.add_argument("--out", required=True, help="output pack path")
    args = parser.parse_args()

    apps = Path(args.apps)
    # The native Reader is built into mOS. CrossPoint/CrossInk are separate
    # reader firmwares; their mOS ports are historical experiments, not starter
    # apps. Keep the packages for sideloading, but do not ship them.
    excluded = {"crosspoint.mospkg", "crossink.mospkg", "doom.mospkg",
                "microslate.mospkg", "opencode.mospkg"}
    if args.minimal:
        packages = [apps / app / f"{app}.mospkg" for app in ("calculator", "timer")]
    else:
        packages = sorted(p for p in apps.rglob("*.mospkg") if p.is_file() and p.name not in excluded)
    blob = bytearray()
    names = []
    for path in packages:
        name = path.name.encode("utf-8")
        data = path.read_bytes()
        if len(name) > 0xFFFF:
            print(f"skip {path}: name too long", file=sys.stderr)
            continue
        if not package_has_icon(data):
            print(f"warning: {path.name} has no icon.mosic; repack with mospkg pack")
        blob += struct.pack("<H", len(name)) + name + struct.pack("<I", len(data)) + data
        names.append(f"{path.name}({len(data)})")

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(blob)
    print(f"{len(packages)} package(s), {len(blob)} bytes: {' '.join(names)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
