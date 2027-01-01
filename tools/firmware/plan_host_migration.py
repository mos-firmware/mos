#!/usr/bin/env python3
"""Validate a built peer-slot profile and print a read-only migration manifest.

Does not flash. Bootloader compatibility and explicit approval are device gates.
"""
import argparse
import hashlib
import json
import struct
from pathlib import Path


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def plan(build, backup=None):
    if 'CONFIG_ESPTOOLPY_FLASHMODE_QIO=y' not in (build / 'sdkconfig').read_text():
        raise ValueError("Host migration requires a QIO build and its matching bootloader")
    args = json.loads((build / "flasher_args.json").read_text())
    expected = {"bootloader": 0x2000, "partition-table": 0x8000, "otadata": 0xD000,
                "app": 0x10000, "font_data": 0xB10000}
    files = []
    for name, offset in expected.items():
        info = args[name]
        if int(info["offset"], 0) != offset:
            raise ValueError(f"Unexpected {name} offset")
        path = (build / info["file"]).resolve()
        if not path.is_file():
            raise ValueError(f"Missing {name}: {path}")
        files.append({"name": name, "offset": hex(offset), "path": str(path),
                      "size": path.stat().st_size, "sha256": sha(path)})
    actual_files = {int(offset, 0): (build / path).resolve()
                    for offset, path in args["flash_files"].items()}
    if actual_files != {int(item["offset"], 0): Path(item["path"]) for item in files}:
        raise ValueError("Unexpected extra flash artifacts; NVS and reserved regions must be preserved")
    if args["extra_esptool_args"]["chip"] != "esp32s31" or args["flash_settings"]["flash_size"] != "16MB":
        raise ValueError("Unexpected chip or flash capacity")
    table = (build / args["partition-table"]["file"]).read_bytes()
    entries = {}
    for pos in range(0, len(table), 32):
        magic, typ, sub, offset, size, label, flags = struct.unpack_from("<HBBII16sI", table, pos)
        if magic != 0x50AA:
            break
        if flags:
            raise ValueError("Unexpected encrypted/read-only partition flags")
        entries[label.split(b"\0", 1)[0].decode()] = (typ, sub, offset, size)
    required = {"nvs": (1, 2, 0x9000, 0x4000), "otadata": (1, 0, 0xD000, 0x2000),
                "phy_init": (1, 1, 0xF000, 0x1000), "ota_0": (0, 0x10, 0x10000, 0x580000),
                "ota_1": (0, 0x11, 0x590000, 0x580000),
                "font_data": (1, 0x40, 0xB10000, 0x4E0000),
                "coredump": (1, 3, 0xFF0000, 0x10000)}
    if entries != required:
        raise ValueError("Partition table does not match the reviewed peer-slot layout")
    app = (build / args["app"]["file"]).read_bytes()
    if app[0x120:0x128] != b"MOSWITCH" or app[0x130:0x134] != b"mos\0" or len(app) > 0x580000:
        raise ValueError("Not a fitting mOS host image")
    if next(item["size"] for item in files if item["name"] == "font_data") > 0x4E0000:
        raise ValueError("Font pack does not fit")
    saved = None
    if backup:
        if backup.stat().st_size != 0x1000000:
            raise ValueError("Recovery backup must be exactly 16 MiB")
        saved = {"path": str(backup.resolve()), "sha256": sha(backup)}
    return {"profile": "mos-peer-slots-v1", "device": "metalio_eink4_plus", "shared_flash_mode": "qio", "files": files,
            "preserve": ["0x0000..0x1fff", "NVS 0x9000..0xcfff", "phy_init 0xf000..0xffff"],
            "backup": saved, "flash_authorized": False,
            "device_gates": ["Verify complete recovery backup and connected 470 identity",
                             "Test one bootloader with mOS and the pinned Plus image",
                             "Approve full migration; app-only vendor rollback ends",
                             "Write and read back app, fonts, bootloader and OTA data; partition table last"]}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("--backup", type=Path)
    opts = parser.parse_args()
    print(json.dumps(plan(opts.build_dir.resolve(), opts.backup), indent=2))
