#!/usr/bin/env python3
"""Boot the mOS recovery app in esp-emu against the reader+writer flash layout.

Linux only (needs esp-emu and the IDF environment for the NVS generator):

    . ~/esp-idf/export.sh
    python3 tools/firmware/test_recovery_emu.py \\
        --mos-build os/build/<triple build> --recovery os/recovery/build/mos_recovery.bin

The mOS build must use partitions/mos-triple.csv. Each scenario assembles a
fresh 16 MiB flash image (shared bootloader, table, NVS, otadata, ota_0, factory)
and a FAT16 card, runs the real bootloader, and checks the console for which
image finally booted (identified by the app descriptor's ELF SHA256). Nothing
here touches a device.
"""
import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

FLASH = 16 * 1024 * 1024
BOOTLOADER, TABLE, NVS, OTADATA, OTA0, FACTORY = 0x2000, 0x8000, 0x9000, 0xD000, 0x10000, 0xF30000
NVS_SIZE = 0x4000
ELF_SHA = 0x20 + 144  # esp_app_desc_t.app_elf_sha256 in a bare app image
ROOT = Path(__file__).resolve().parents[2]


def resign(image):
    """Recompute the XOR checksum and appended SHA-256 after editing segment data."""
    pos, check = 24, 0xEF
    for _ in range(image[1]):
        length = struct.unpack_from("<I", image, pos + 4)[0]
        pos += 8
        for byte in image[pos:pos + length]:
            check ^= byte
        pos += length
    end = (pos + 16) & ~15
    body = bytearray(image[:end])
    for i in range(pos, end):
        body[i] = 0
    body[end - 1] = check
    return bytes(body) + hashlib.sha256(bytes(body)).digest()


def make_old(new):
    """A different, valid mOS image: same code, distinct identity."""
    edited = bytearray(new[:len(new) - 32])
    edited[ELF_SHA:ELF_SHA + 32] = bytes([0xAA]) * 32
    edited[0x30:0x30 + 8] = b"old-mos\x00"
    return resign(bytes(edited))


def elf_prefix(image):
    return image[ELF_SHA:ELF_SHA + 32].hex()[:8]


def make_nvs(work, request):
    blob = work / "hostupd.bin"
    csv = work / "nvs.csv"
    out = work / "nvs.bin"
    if request:
        blob.write_bytes(struct.pack("<II32s", 1, request[0], request[1]))
        csv.write_text("key,type,encoding,value\nmos_fw,namespace,,\nhostupd,file,binary,%s\n" % blob)
    else:
        csv.write_text("key,type,encoding,value\nmos_fw,namespace,,\n")
    for command in ([sys.executable, "-m", "esp_idf_nvs_partition_gen"],
                    [sys.executable, os.path.expandvars(
                        "$IDF_PATH/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py")]):
        result = subprocess.run(command + ["generate", str(csv), str(out), hex(NVS_SIZE)],
                                capture_output=True, text=True)
        if result.returncode == 0 and out.exists():
            return out.read_bytes()
    raise SystemExit("no NVS generator available (source ~/esp-idf/export.sh): " + result.stderr[-300:])


def make_flash(work, build, recovery, ota0, request):
    flash = bytearray(b"\xff" * FLASH)
    args = json.loads((build / "flasher_args.json").read_text())

    def put(offset, data):
        flash[offset:offset + len(data)] = data

    put(BOOTLOADER, (build / args["bootloader"]["file"]).read_bytes())
    put(TABLE, (build / args["partition-table"]["file"]).read_bytes())
    put(NVS, make_nvs(work, request))
    if ota0 is not None:
        put(OTA0, ota0)
    put(FACTORY, recovery.read_bytes())  # otadata stays blank: boots the factory slot
    path = work / "flash.bin"
    path.write_bytes(flash)
    return path


def make_sd(work, files):
    tree = work / "sdtree"
    shutil.rmtree(tree, ignore_errors=True)
    tree.mkdir()
    for name in ("apps", "shared", "user"):
        (tree / "metalio" / "e-ink" / name).mkdir(parents=True)
    for rel, data in files.items():
        target = tree / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    subprocess.run([sys.executable, str(ROOT / "tools/emu/mkfat_tree.py"), "--size-mb", "64", "--force",
                    str(tree), str(work / "sd.img")], check=True, capture_output=True)


def run_emu(work, flash, expect, timeout):
    board = work / "board.json"
    shutil.copy(ROOT / "tools/emu/board/metalio-e-ink4-plus.json", board)
    log = work / "console.log"
    emu = os.environ.get("ESP_EMU") or shutil.which("esp-emu") or str(Path.home() / ".local/bin/esp-emu")
    with open(log, "w") as out:
        subprocess.run([emu, "--chip", "esp32s31", "--firmware", str(flash), "--psram-size", "16M",
                        "--cosim-board", str(board), "--exit-on", expect, "--timeout", "%ds" % timeout],
                       stdout=out, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
    return log.read_text(errors="replace")


def after(text, marker):
    index = text.find(marker)
    return text[index:] if index >= 0 else ""


def check(name, ok, detail=""):
    print(("PASS  " if ok else "FAIL  ") + name + ("" if ok else "  " + detail))
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mos-build", type=Path, required=True)
    ap.add_argument("--recovery", type=Path, required=True)
    ap.add_argument("--timeout", type=int, default=150)
    ap.add_argument("--keep", action="store_true", help="keep scenario directories and logs")
    ap.add_argument("--only", default="", help="run scenarios whose title contains this text")
    opts = ap.parse_args()

    build = opts.mos_build.resolve()
    new = (build / "mos_core.bin").read_bytes()
    old = make_old(new)
    new_id, old_id = elf_prefix(new), elf_prefix(old)
    new_hash = hashlib.sha256(new).digest()
    cache = "metalio/e-ink/firmwares/%s.bin" % new_hash.hex()
    boot = "mos core boot"
    passed = True

    def scenario(title, ota0, request, files, expect_running, expect_lines, forbid_lines=()):
        nonlocal passed
        if opts.only not in title:
            return
        work = Path(tempfile.mkdtemp(prefix="mos-recovery-emu."))
        try:
            flash = make_flash(work, build, opts.recovery.resolve(), ota0, request)
            make_sd(work, files)
            log = run_emu(work, flash, boot, opts.timeout)
            tail = after(log, "starting mOS") or log
            ok = check(title + ": mOS boots", boot in log, log[-400:])
            ok &= check(title + ": expected image runs", ("ELF file SHA256:  " + expect_running) in tail,
                        "wanted %s in:\n%s" % (expect_running, tail[:600]))
            for line in expect_lines:
                ok &= check(title + ": log has '%s'" % line, line in log, log[-600:])
            for line in forbid_lines:
                ok &= check(title + ": log lacks '%s'" % line, line not in log)
            passed &= ok
        finally:
            if opts.keep:
                print("kept", work)
            else:
                shutil.rmtree(work, ignore_errors=True)

    scenario("boot-through (no request)", new, None, {}, new_id, ["mOS recovery", "starting mOS"],
             ["installed"])
    scenario("update applied", old, (len(new), new_hash), {cache: new}, new_id,
             ["update requested", "installed", "starting mOS"])
    corrupt = bytearray(new)
    corrupt[1000] ^= 0xFF
    scenario("corrupt saved copy keeps old mOS", old, (len(new), new_hash), {cache: bytes(corrupt)}, old_id,
             ["update not applied", "starting mOS"], ["to ota_0"])
    scenario("missing saved copy keeps old mOS", old, (len(new), new_hash), {}, old_id,
             ["update not applied", "starting mOS"])
    # Power lost mid-write: ota_0's boot sector is erased and the request is still pending.
    torn = bytes([0xFF]) * 4096 + old[4096:len(old) // 2]
    scenario("interrupted write resumes", torn, (len(new), new_hash), {cache: new}, new_id,
             ["update requested", "installed", "starting mOS"])
    scenario("no mOS: install from /firmwares", None, None, {"firmwares/mos.bin": new}, new_id,
             ["no bootable mOS", "installed", "starting mOS"])
    print("ALL PASS" if passed else "FAILED")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
