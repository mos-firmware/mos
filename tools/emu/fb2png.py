#!/usr/bin/env python3
"""Render an EPDiy 1-bit framebuffer dump as a PNG.

Mos keeps the UI canvas as 684x1216 I1 with a stride of 88 bytes
(os/components/mos_hal/mos_hal_epd.c: MOS_FB_STRIDE). In that buffer a set
bit is white and a clear bit is ink, which is how EPDiy fills it.

    python3 tools/emu/fb2png.py --width 684 --height 1216 --stride 88 fb.bin out.png

No third-party modules (zlib only), so it runs anywhere Python 3 does.
"""
import argparse
import struct
import sys
import zlib


def png_chunk(tag, payload):
    return (struct.pack(">I", len(payload)) + tag + payload
            + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF))


def render(src, dst, width, height, stride, invert):
    data = open(src, "rb").read()
    need = stride * height
    if len(data) < need:
        raise SystemExit("%s holds %d bytes, %dx%d stride %d needs %d"
                         % (src, len(data), width, height, stride, need))

    rows = []
    ink = 0
    for y in range(height):
        row = bytearray(b"\x00")          # PNG filter: none
        base = y * stride
        for x in range(width):
            bit = (data[base + (x >> 3)] >> (7 - (x & 7))) & 1
            if invert:
                bit ^= 1
            if not bit:
                ink += 1
            v = 255 if bit else 0
            row += bytes((v, v, v))
        rows.append(bytes(row))
    raw = b"".join(rows)

    png = (b"\x89PNG\r\n\x1a\n"
           + png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
           + png_chunk(b"IDAT", zlib.compress(raw, 9))
           + png_chunk(b"IEND", b""))
    with open(dst, "wb") as f:
        f.write(png)
    return 100.0 * ink / (width * height)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("src", help="raw 1bpp framebuffer dump")
    ap.add_argument("dst", help="PNG to write")
    ap.add_argument("--width", type=int, default=684)
    ap.add_argument("--height", type=int, default=1216)
    ap.add_argument("--stride", type=int, default=88)
    ap.add_argument("--invert", action="store_true", help="treat set bits as ink")
    args = ap.parse_args()

    ink = render(args.src, args.dst, args.width, args.height, args.stride, args.invert)
    print("%s: %dx%d stride %d, ink %.1f%%" % (args.dst, args.width, args.height,
                                               args.stride, ink))


if __name__ == "__main__":
    main()
