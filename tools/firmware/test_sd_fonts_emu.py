#!/usr/bin/env python3
"""Boot mOS with the reader font pack on SD (no font_data partition) in esp-emu.

Linux only. Needs an mOS build for partitions/mos-triple.csv with
-DMOS_FIRMWARE_HOST=ON -DMOS_FONTS_ON_SD=ON -DMOS_READER_AUTOTEST=ON
-DMOS_APP_SWEEP=ON (the recovery app only boots an mOS that carries the host marker), the recovery app
build, and the stock pack (vendor/main/assets/fonts/font.fontpack):

    . ~/esp-idf/export.sh
    python3 tools/firmware/test_sd_fonts_emu.py --mos-build os/build/<dir> \\
        --recovery os/recovery/build/mos_recovery.bin --pack <font.fontpack>

Flash is laid out as on the device (recovery in the factory slot starts mOS in
ota_0). Scenario A has the pack on the card and expects the Reader suite to pass
with the pack in PSRAM. Scenario B has no pack: the reader must report it and not
crash. Nothing here touches a device.
"""
import argparse
import sys
import tempfile
import shutil
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_recovery_emu as emu  # noqa: E402

FONT_PATH = "metalio/e-ink/fonts/font.fontpack"
CRASH = ("Guru Meditation", "abort()", "Backtrace:", "assert failed", "panic")


def run(title, build, recovery, mos, files, expect, timeout, want, forbid, keep):
    work = Path(tempfile.mkdtemp(prefix="mos-fonts-emu."))
    ok = True
    try:
        flash = emu.make_flash(work, build, recovery, mos, None)
        emu.make_sd(work, files)
        log = emu.run_emu(work, flash, expect, timeout)
        ok &= emu.check(title + ": reached '%s'" % expect, expect in log, log[-500:])
        for line in want:
            ok &= emu.check(title + ": log has '%s'" % line, line in log, log[-500:])
        for line in list(forbid) + list(CRASH):
            ok &= emu.check(title + ": log lacks '%s'" % line, line not in log, log[-500:])
    finally:
        if keep:
            print("kept", work)
        else:
            shutil.rmtree(work, ignore_errors=True)
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mos-build", type=Path, required=True)
    ap.add_argument("--recovery", type=Path, required=True)
    ap.add_argument("--pack", type=Path, required=True)
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--keep", action="store_true")
    opts = ap.parse_args()
    build = opts.mos_build.resolve()
    mos = (build / "mos_core.bin").read_bytes()
    pack = opts.pack.read_bytes()
    good = True
    good &= run("fonts on SD", build, opts.recovery.resolve(), mos, {FONT_PATH: pack},
                "reader_suite=PASS", opts.timeout, ["SD pack read", "SD pack in PSRAM"], [], opts.keep)
    good &= run("no fonts on SD", build, opts.recovery.resolve(), mos, {},
                "reader font pack not ready", opts.timeout, [], ["SD pack in PSRAM", "reader_suite=PASS"], opts.keep)
    print("ALL PASS" if good else "FAILED")
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
