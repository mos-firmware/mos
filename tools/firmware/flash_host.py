#!/usr/bin/env python3
"""Execute an explicitly approved peer-slot migration on Windows.

Requires a fresh full backup and the reviewed artifact bundle. Defaults to a
read-only plan; --execute requires prior user approval of the full migration.
Device must remain in download mode after the backup. The table is written last,
then all writes and preserved regions are checked before a separate reset.
"""
import argparse
import hashlib
import json
import re
from pathlib import Path
import struct
import subprocess


def sha(data):
    return hashlib.sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("artifacts", type=Path)
    parser.add_argument("--backup", type=Path, required=True)
    parser.add_argument("--backup-sha256", required=True)
    parser.add_argument("--expected-mac", required=True)
    parser.add_argument("--port", default="COM5")
    parser.add_argument("--esptool", default="esptool")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--execute", action="store_true")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    before = args.backup.read_bytes()
    if len(before) != 0x1000000 or sha(before) != args.backup_sha256.lower():
        raise ValueError("Fresh 16 MiB recovery backup/hash mismatch")
    receipt = json.loads((args.artifacts / "receipt.json").read_text())
    images = {}
    for name, info in receipt["files"].items():
        data = (args.artifacts / name).read_bytes()
        if len(data) != info["size"] or sha(data) != info["sha256"]:
            raise ValueError(f"Reviewed artifact mismatch: {name}")
        images[name] = data
    expected = {"nvs": (1, 2, 0x9000, 0x4000), "otadata": (1, 0, 0xd000, 0x2000),
                "phy_init": (1, 1, 0xf000, 0x1000), "ota_0": (0, 0x10, 0x10000, 0x580000),
                "ota_1": (0, 0x11, 0x590000, 0x580000),
                "font_data": (1, 0x40, 0xb10000, 0x4e0000),
                "coredump": (1, 3, 0xff0000, 0x10000)}
    table = images["partition-table.bin"]
    entries = {}
    for pos in range(0, len(table), 32):
        magic, typ, sub, offset, size, label, flags = struct.unpack_from("<HBBII16sI", table, pos)
        if magic != 0x50aa:
            break
        if flags:
            raise ValueError("Unexpected partition flags")
        entries[label.split(b"\0", 1)[0].decode()] = (typ, sub, offset, size)
    if entries != expected:
        raise ValueError("Not the approved peer-slot partition table")
    app = images["mos_core.bin"]
    if app[0x120:0x128] != b"MOSWITCH" or app[0x130:0x134] != b"mos\0" or len(app) > 0x580000:
        raise ValueError("Invalid host marker or image size")
    if len(images["font.fontpack"]) > 0x4e0000 or len(images["mos-bootloader.bin"]) > 0x6000:
        raise ValueError("Artifact exceeds its flash region")
    writes = [(0x2000, "mos-bootloader.bin"), (0xd000, "ota_data_initial.bin"),
              (0x10000, "mos_core.bin"), (0xb10000, "font.fontpack")]
    print("Verified backup and artifacts. Table-last plan:", flush=True)
    for offset, name in writes + [(0x8000, "partition-table.bin")]:
        print(f"  {offset:#08x} {name}: {len(images[name])} bytes {sha(images[name])}", flush=True)
    if not args.execute:
        print("Plan only; no device access.")
        return
    if receipt.get('shared_flash_mode') != 'qio':
        raise ValueError("Refusing obsolete bundle without reviewed QIO host/bootloader metadata")
    readback = args.out / "post-migration.bin"
    if readback.exists():
        raise FileExistsError("Do not overwrite a prior verification readback")

    base = [args.esptool, "--chip", "esp32s31", "-p", args.port, "-b", "460800",
            "--before", "no-reset", "--after", "no-reset"]

    def run(label, parameters):
        log = args.out / (label + ".log")
        print(f"Running {label}; log {log}", flush=True)
        with log.open("w", encoding="utf-8") as f:
            result = subprocess.run(base + parameters, stdout=f, stderr=subprocess.STDOUT)
        if result.returncode:
            raise RuntimeError(f"{label} failed; device left in download mode. See {log}")
        return log.read_text(encoding="utf-8", errors="replace")

    identity = run("identity", ["flash-id"])
    device = re.search(r"Device:\s*([0-9a-fA-F]+)", identity)
    jedec = int(device.group(1), 16) if device else None
    # esptool 5.6 reports this S31's 85:2018 flash as Unknown. JEDEC density
    # 0x18 is 2**24 bytes; also refuse a smaller device wrapping the backup.
    capacity_ok = "16mb" in identity.lower() or (jedec is not None and (jedec & 0xff) == 0x18)
    if (args.expected_mac.lower() not in identity.lower() or "esp32-s31" not in identity.lower()
            or jedec is None or not capacity_ok or before[:0x800000] == before[0x800000:]):
        raise ValueError("Connected MAC or detected 16 MiB flash does not match")
    print(f"Identity confirmed; JEDEC device {jedec:#06x}, 16 MiB density.", flush=True)
    parameters = ["write-flash", "--flash-mode", "dio", "--flash-size", "16MB", "--flash-freq", "80m"]
    for offset, name in writes:
        parameters += [hex(offset), str(args.artifacts / name)]
    run("write-images", parameters)
    run("write-table-last", ["write-flash", "0x8000", str(args.artifacts / "partition-table.bin")])
    run("readback", ["read-flash", "0", "0x1000000", str(readback)])
    after = readback.read_bytes()
    if len(after) != len(before):
        raise ValueError("Incomplete flash readback; do not reset")
    for offset, name in writes + [(0x8000, "partition-table.bin")]:
        data = images[name]
        if after[offset:offset + len(data)] != data:
            raise ValueError(f"Readback mismatch: {name}; do not reset")
    preserved = {}
    for name, start, size in [("reserved", 0, 0x2000), ("nvs", 0x9000, 0x4000), ("phy", 0xf000, 0x1000)]:
        if after[start:start + size] != before[start:start + size]:
            raise ValueError(f"Preserved {name} changed; do not reset")
        preserved[name] = sha(after[start:start + size])
    result = {"mac": args.expected_mac, "jedec_device": hex(jedec), "backup_sha256": sha(before), "readback_sha256": sha(after),
              "preserved": preserved, "written": {name: sha(images[name]) for _, name in writes + [(0x8000, "partition-table.bin")]}}
    (args.out / "verification.json").write_text(json.dumps(result, indent=2) + "\n")
    print("All images read back exactly; reserved sectors, NVS and PHY are unchanged. Ready for reset.", flush=True)


if __name__ == "__main__":
    main()
