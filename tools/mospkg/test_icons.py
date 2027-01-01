#!/usr/bin/env python3
"""W36 icon pipeline test: every app's icon.png -> icon.mosic.

Runs the pack-time converter over all `apps/<id>/icon.png`, validates each
`icon.mosic` header and size, optionally stages the files for the host preview
harness (`--stage DIR` writes `DIR/<id>/icon.mosic`, which build.sh points
MOS_PREVIEW_APPS_ROOT at), and renders a 2x contact sheet PNG so the 80x80
1-bit result can be reviewed without a device.

    python tools/mospkg/test_icons.py
    python tools/mospkg/test_icons.py --stage /tmp/mos-icons/apps
"""
import argparse
import glob
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)

import mospkg  # noqa: E402


def render_sheet(icons, path, scale=2, gap=16, cols=4):
    """Write a 1-bit PNG: icons at `scale`, hairline frames, white paper."""
    cell = mospkg.MOSIC_TILE * scale
    rows_of_icons = (len(icons) + cols - 1) // cols
    width = gap + cols * (cell + gap)
    height = gap + rows_of_icons * (cell + gap)
    stride = (width + 7) // 8
    buf = bytearray(b"\xff" * (stride * height))  # 1 = white paper

    def ink(x, y):
        if 0 <= x < width and 0 <= y < height:
            buf[y * stride + (x >> 3)] &= ~(0x80 >> (x & 7))

    for index, (name, mosic) in enumerate(icons):
        cx = gap + (index % cols) * (cell + gap)
        cy = gap + (index // cols) * (cell + gap)
        # 1 px frame, like the home tile hairline
        for x in range(cell + 2):
            ink(cx - 1 + x, cy - 1)
            ink(cx - 1 + x, cy + cell)
        for y in range(cell + 2):
            ink(cx - 1, cy - 1 + y)
            ink(cx + cell, cy - 1 + y)

        width_px, height_px, _, _ = mospkg.mosic_info(mosic, name)
        row_bytes = (width_px + 7) // 8
        for ty in range(height_px * scale):
            source = mosic[mospkg.MOSIC_HEADER + (ty // scale) * row_bytes:]
            for tx in range(width_px * scale):
                sx = tx // scale
                if not (source[sx >> 3] >> (7 - (sx & 7))) & 1:
                    ink(cx + tx, cy + ty)

    rows = [bytes(buf[y * stride:(y + 1) * stride]) for y in range(height)]
    png = mospkg.png_encode_gray1(width, height, rows)
    with open(path, "wb") as handle:
        handle.write(png)
    return width, height, len(png)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--stage", help="write <dir>/<id>/icon.mosic for the harness")
    parser.add_argument("--sheet",
                        default=os.path.join(REPO, "os", "components", "shell",
                                             "preview", "app-icons.png"))
    parser.add_argument("--apps", default=os.environ.get("MOS_APPS_DIR", os.path.join(REPO, "..", "mos-apps", "apps")),
                        help="folder of app sources (default: $MOS_APPS_DIR, else ../mos-apps/apps)")
    parser.add_argument("--scale", type=int, default=2)
    args = parser.parse_args()

    paths = sorted(glob.glob(os.path.join(args.apps, "*", "icon.png")))
    if not paths:
        print("no apps/*/icon.png found", file=sys.stderr)
        return 1

    icons = []
    failures = 0
    for path in paths:
        app_id = os.path.basename(os.path.dirname(path))
        with open(path, "rb") as handle:
            data = handle.read()
        try:
            mosic = mospkg.png_to_mosic(data, path)
            width, height, row_bytes, payload = mospkg.mosic_info(mosic, path)
            if mosic[:4] != mospkg.MOSIC_MAGIC:
                raise ValueError("magic is not MOSI")
            if (width, height) != (mospkg.MOSIC_TILE, mospkg.MOSIC_TILE):
                raise ValueError(f"{width}x{height}, expected 80x80")
            if len(mosic) != mospkg.MOSIC_HEADER + payload:
                raise ValueError("size does not match width*height")
        except ValueError as exc:
            failures += 1
            print(f"FAIL  {app_id:12} {exc}")
            continue

        ink = sum(byte.bit_count() for byte in mosic[mospkg.MOSIC_HEADER:])
        print(f"ok    {app_id:12} 80x80  1-bit  {row_bytes} B/row  {len(mosic)} B  "
              f"{100 * ink // (width * height)}% paper")
        icons.append((app_id, mosic))

        if args.stage:
            directory = os.path.join(args.stage, app_id)
            os.makedirs(directory, exist_ok=True)
            with open(os.path.join(directory, "icon.mosic"), "wb") as handle:
                handle.write(mosic)

    if icons:
        width, height, size = render_sheet(icons, args.sheet, max(1, args.scale))
        print(f"sheet: {args.sheet}  {width}x{height}, {size} B")
    if args.stage:
        print(f"staged {len(icons)} icon(s) under {args.stage}")
    print(f"{len(icons)} ok, {failures} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
