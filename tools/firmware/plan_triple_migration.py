#!/usr/bin/env python3
"""Validate a built reader+writer+mOS profile and print a read-only migration manifest.

Does not flash. The table is os/partitions/mos-triple.csv (a proposal). SD-hosted
fonts, the factory-slot recovery app and a writer port are prerequisites; see
docs/FLASH-LAYOUTS.md. The recovery image is the only writer of ota_0
after migration, so it is required and checked like the other artifacts.
"""
import argparse
import hashlib
import json
import struct
from pathlib import Path

MOS_SLOT = 0x480000
RECOVERY_OFFSET = 0xF30000
RECOVERY_SLOT = 0xC0000
EXPECTED_FILES = {"bootloader": 0x2000, "partition-table": 0x8000, "otadata": 0xD000,
                  "app": 0x10000}
REQUIRED = {"nvs": (1, 2, 0x9000, 0x4000), "otadata": (1, 0, 0xD000, 0x2000),
            "phy_init": (1, 1, 0xF000, 0x1000),
            "ota_0": (0, 0x10, 0x10000, MOS_SLOT),
            "ota_1": (0, 0x11, 0x490000, 0x5A0000),
            "ota_2": (0, 0x12, 0xA30000, 0x500000),
            "factory": (0, 0x00, RECOVERY_OFFSET, RECOVERY_SLOT),
            "coredump": (1, 3, 0xFF0000, 0x10000)}
ESP_IMAGE_MAGIC = bytes([0xE9])
RECOVERY_ID = b"mos-recovery" + bytes(1)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def plan(build, recovery, backup=None):
    if 'CONFIG_ESPTOOLPY_FLASHMODE_QIO=y' not in (build / 'sdkconfig').read_text():
        raise ValueError("Migration requires a QIO build and its matching bootloader")
    args = json.loads((build / "flasher_args.json").read_text())
    files = []
    for name, offset in EXPECTED_FILES.items():
        info = args[name]
        # With a factory partition, IDF's default target for the app image is the
        # factory slot. The manifest writes mOS to ota_0 explicitly instead; never
        # flash this layout with `idf.py flash`.
        allowed = {offset, RECOVERY_OFFSET} if name == "app" else {offset}
        if int(info["offset"], 0) not in allowed:
            raise ValueError(f"Unexpected {name} offset")
        path = (build / info["file"]).resolve()
        if not path.is_file():
            raise ValueError(f"Missing {name}: {path}")
        files.append({"name": name, "offset": hex(offset), "path": str(path),
                      "size": path.stat().st_size, "sha256": sha(path)})
    rec = recovery.read_bytes()
    if (len(rec) > RECOVERY_SLOT or rec[:1] != ESP_IMAGE_MAGIC or rec[0x120:0x128] != b"MOSWITCH" or
            rec[0x130:0x130 + len(RECOVERY_ID)] != RECOVERY_ID):
        raise ValueError("Not a fitting mOS recovery image")
    files.append({"name": "recovery", "offset": hex(RECOVERY_OFFSET), "path": str(recovery.resolve()),
                  "size": len(rec), "sha256": sha(recovery)})
    app_path = (build / args["app"]["file"]).resolve()
    actual_files = {(0x10000 if (build / path).resolve() == app_path else int(offset, 0)):
                    (build / path).resolve() for offset, path in args["flash_files"].items()}
    if actual_files != {int(item["offset"], 0): Path(item["path"]) for item in files
                        if item["name"] != "recovery"}:
        raise ValueError("Unexpected extra flash artifacts; fonts live on SD and NVS/reserved regions are preserved")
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
    if entries != REQUIRED:
        raise ValueError("Partition table does not match the proposed reader+writer+mOS layout")
    app = (build / args["app"]["file"]).read_bytes()
    if app[0x120:0x128] != b"MOSWITCH" or app[0x130:0x134] != b"mos" + bytes(1):
        raise ValueError("Not an mOS host image")
    if len(app) > MOS_SLOT:
        raise ValueError(f"mOS image {len(app)} B exceeds its {MOS_SLOT} B slot")
    saved = None
    if backup:
        if backup.stat().st_size != 0x1000000:
            raise ValueError("Recovery backup must be exactly 16 MiB")
        saved = {"path": str(backup.resolve()), "sha256": sha(backup)}
    return {"profile": "mos-reader-writer-v1", "device": "metalio_eink4_plus",
            "shared_flash_mode": "qio", "files": files,
            "mos_image_bytes": len(app), "mos_slot_bytes": MOS_SLOT,
            "mos_slot_headroom": MOS_SLOT - len(app),
            "recovery_slot_headroom": RECOVERY_SLOT - len(rec),
            "preserve": ["0x0000..0x1fff", "NVS 0x9000..0xcfff", "phy_init 0xf000..0xffff"],
            "backup": saved, "flash_authorized": False,
            "device_gates": ["Verify complete recovery backup and connected 470 identity",
                             "SD font loading and no-SD handling verified in this mOS",
                             "Reader and writer ports carry the mOS return hook and updater guards",
                             "Recovery app boots from the factory slot, updates ota_0 and selects it",
                             "Approve full migration; the mOS swap update is replaced by recovery-app update",
                             "Write and read back app, recovery, bootloader and OTA data; partition table last",
                             "Reinstall the reader from SD at its new offset, then install the writer"]}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("--recovery", type=Path, required=True)
    parser.add_argument("--backup", type=Path)
    opts = parser.parse_args()
    print(json.dumps(plan(opts.build_dir.resolve(), opts.recovery.resolve(), opts.backup), indent=2))
