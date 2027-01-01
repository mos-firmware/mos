"""Prepare regular TTF/OTF faces for the LAN updater. No device changes.

python tools/reader_fonts.py --dir build/updates --cache build/font-cache Literata Bitter
python tools/reader_fonts.py --dir build/updates --cache build/font-cache --all

Source mapping derived from crosspoint-reader/crosspoint-reader develop,
lib/EpdFont/scripts/sd-fonts.yaml. Retain upstream font licensing for personal
use. Review each source license before redistributing. Requires fonttools.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
from pathlib import Path
import urllib.request
from http.client import IncompleteRead
import time

from fontTools.ttLib import TTFont
from fontTools.varLib.instancer import instantiateVariableFont

CATALOG = json.loads(Path(__file__).with_name("reader-fonts.json").read_text())


def fetch(spec):
    """Retry only the affected range on slow links to large CJK files."""
    size = spec["size"]
    data = bytearray()
    while len(data) < size:
        start = len(data)
        end = min(start + 262144, size) - 1
        req = urllib.request.Request(spec["url"], headers={"Range": f"bytes={start}-{end}"})
        for attempt in range(3):
            try:
                with urllib.request.urlopen(req, timeout=45) as response:
                    if response.status == 200 and start == 0:
                        return response.read(size + 1)
                    if response.getheader("Content-Range") != f"bytes {start}-{end}/{size}":
                        raise OSError("unexpected font range")
                    part = response.read(end - start + 2)
                    if len(part) != end - start + 1:
                        raise OSError("short font range")
                    data.extend(part)
                    break
            except (OSError, IncompleteRead):
                if attempt == 2:
                    raise
                time.sleep(1 + attempt)
    return bytes(data)


def prepare(name, cache, folder):
    spec = CATALOG[name]
    filename = name + spec["url"][-4:]
    source = cache / filename
    dst = folder / filename
    if source.resolve() == dst.resolve():
        raise ValueError("use a separate cache directory")
    data = source.read_bytes() if source.exists() else fetch(spec)
    if len(data) != spec["size"] or sha256(data).hexdigest() != spec["sha256"]:
        raise ValueError("source checksum mismatch")
    if not source.exists():
        source.write_bytes(data)
    tmp = dst.with_suffix(dst.suffix + ".part")
    with TTFont(source) as font:
        if not font.getBestCmap() or not ("glyf" in font or "CFF " in font):
            raise ValueError("unsupported outline format")
        if "variable" in spec:
            axes = {a.axisTag: a.defaultValue for a in font["fvar"].axes}
            axes.update(spec["variable"])
            instantiateVariableFont(font, axes, inplace=True)
            font.save(tmp)
        else:
            tmp.write_bytes(data)
    tmp.replace(dst)
    return dst.stat().st_size


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dir", type=Path, required=True)
    ap.add_argument("--cache", type=Path, required=True)
    ap.add_argument("--all", action="store_true")
    ap.add_argument("names", nargs="*")
    args = ap.parse_args()
    names = list(CATALOG) if args.all else list(dict.fromkeys(args.names))
    if not names or set(names) - CATALOG.keys():
        ap.error("choose --all or names from " + ", ".join(CATALOG))
    folder = args.dir / "fonts"
    folder.mkdir(parents=True, exist_ok=True)
    args.cache.mkdir(parents=True, exist_ok=True)
    failed = []
    with ThreadPoolExecutor(4) as pool:
        tasks = {n: pool.submit(prepare, n, args.cache, folder) for n in names}
        for name, task in tasks.items():
            try:
                print(name, task.result(), flush=True)
            except Exception as error:
                print(name, error, flush=True)
                failed.append(name)
    if failed:
        raise SystemExit("Failed: " + ", ".join(failed))


if __name__ == "__main__":
    main()
