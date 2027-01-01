#!/usr/bin/env python3
"""Collect one mOS build into a folder that can be flashed with one command.

    python3 tools/firmware/make_install.py os/build/470 --out install

Needs a finished mOS build and recovery build (docs/BUILDING.md). Writes:

    install/install_args   first install: esptool ... write-flash @install_args
    install/update_args    later updates of mOS only
    install/*.bin          the files those two name
    install/sdcard/        copy its contents to the SD card (reader fonts)
    install/SHA256SUMS

It checks the layout, markers and sizes with plan_triple_migration.py first and
never talks to a device. install_args leaves settings (NVS) alone and writes the
partition table last.
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from plan_triple_migration import plan  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
NAMES = {"bootloader": "bootloader.bin", "partition-table": "partition-table.bin", "otadata": "otadata.bin",
         "app": "mos.bin", "recovery": "recovery.bin"}
ORDER = ["recovery", "app", "bootloader", "otadata", "partition-table"]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("build_dir", type=Path)
    ap.add_argument("--recovery", type=Path, default=ROOT / "os/recovery/build/mos_recovery.bin")
    ap.add_argument("--fonts", type=Path, default=ROOT / "vendor/main/assets/fonts/font.fontpack")
    ap.add_argument("--out", type=Path, required=True, help="new or empty folder")
    opts = ap.parse_args()
    build, out = opts.build_dir.resolve(), opts.out.resolve()
    if not opts.recovery.is_file():
        raise SystemExit("recovery app not built: see docs/BUILDING.md (%s)" % opts.recovery)
    if not opts.fonts.is_file():
        raise SystemExit("reader fonts missing: run git submodule update --init (%s)" % opts.fonts)
    if out.exists() and any(out.iterdir()):
        raise SystemExit("%s is not empty" % out)
    try:
        files = {item["name"]: item for item in plan(build, opts.recovery.resolve())["files"]}
    except ValueError as error:
        raise SystemExit("not an installable four-slot build: %s" % error)
    flags = " ".join(json.loads((build / "flasher_args.json").read_text())["write_flash_args"])

    out.mkdir(parents=True, exist_ok=True)
    for name, item in files.items():
        shutil.copyfile(item["path"], out / NAMES[name])
    fonts = out / "sdcard/metalio/e-ink/fonts/font.fontpack"
    fonts.parent.mkdir(parents=True)
    subprocess.run([sys.executable, str(ROOT / "tools/firmware/trim_fontpack.py"), str(opts.fonts), str(fonts)],
                   check=True)
    lines = [flags] + ["%s %s" % (files[name]["offset"], NAMES[name]) for name in ORDER]
    (out / "install_args").write_text("\n".join(lines) + "\n", newline="\n")
    (out / "update_args").write_text("%s\n%s mos.bin\n" % (flags, files["app"]["offset"]), newline="\n")
    sums = ["%s  %s" % (hashlib.sha256(p.read_bytes()).hexdigest(), p.relative_to(out).as_posix())
            for p in sorted(out.rglob("*")) if p.is_file()]
    (out / "SHA256SUMS").write_text("\n".join(sums) + "\n", newline="\n")
    print("ready: %s (mos.bin %d bytes)" % (out, files["app"]["size"]))


if __name__ == "__main__":
    main()
