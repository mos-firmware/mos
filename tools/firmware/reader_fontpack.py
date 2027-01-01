"""Build the optional larger MiSans SD pack on Linux (requires freetype-py)."""
from pathlib import Path
import subprocess
import sys
import tempfile

from trim_fontpack import build_pack, read_pack, trim


def main(output):
    vendor = Path(__file__).resolve().parents[2] / "vendor"
    stock = (vendor / "main/assets/fonts/font.fontpack").read_bytes()
    _, entries = trim(stock, {2}, None)
    with tempfile.TemporaryDirectory() as tmp:
        chars = Path(tmp) / "chars.txt"
        chars.write_text("".join(chr(c) for a, b in [(32, 127), (160, 384), (8192, 8240)]
                                for c in range(a, b)), encoding="utf8")
        extra = Path(tmp) / "large.fontpack"
        subprocess.run([sys.executable, vendor / "tools/fontpack/build_fontpack.py",
                        "--ttf", vendor / "tools/ttf-fonts/MiSans/MiSans-Regular.ttf",
                        "--sizes", "40,44,48,56,64", "--bpps", "2",
                        "--chars-file", chars, "-o", extra], check=True)
        merged = dict(entries)
        merged.update(read_pack(extra.read_bytes()))
        pack = build_pack(sorted(merged.items()))
        assert dict(read_pack(pack)) == merged
        for size in (40, 44, 48, 56, 64):
            assert all((ord(c) << 32 | size << 16 | 2) in merged for c in "Aa0")
        Path(output).write_bytes(pack)


if __name__ == "__main__":
    main(sys.argv[1])
