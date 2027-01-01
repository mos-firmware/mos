"""Generate noto.bin on Linux with freetype-py and the two regular TTFs.

Usage: python3 build.py NotoSerif-Regular.ttf NotoSans-Regular.ttf
The input faces are from RickyOS ecfc977 lib/EpdFont/builtinFonts/source.
See OFL.txt. The output contains independent 2 bpp strikes, one loaded at a time.
"""
import hashlib
from pathlib import Path
import struct
import sys
import zlib

import freetype

SIZES = (18, 25, 28, 30, 36, 40, 44, 48, 56, 64)
HASHES = ("a7e8ea1ab7e7d368b001c892d6148325fffc849a46e030e55e1bdc597bbe939d",
          "fe8c022f48d8dd29f17b744d16f9346f4357e16f7d4f7be58b000ae7c291b614")
CHARS = [*range(32, 127), *range(160, 384), *range(0x2010, 0x2028),
         0x2030, 0x2032, 0x2033, 0x2039, 0x203a, 0x20ac, 0x2122, 0x2212]


def strike(face, size):
    face.set_pixel_sizes(0, size)
    entries = bytearray()
    pixels = bytearray()
    ascent = descent = 0
    for cp in CHARS:
        if not face.get_char_index(cp):
            continue
        face.load_char(cp, freetype.FT_LOAD_RENDER | freetype.FT_LOAD_TARGET_LIGHT)
        g = face.glyph
        bitmap = g.bitmap
        w, h = bitmap.width, bitmap.rows
        ascent = max(ascent, g.bitmap_top)
        descent = max(descent, h - g.bitmap_top)
        assert bitmap.pitch == w
        entries.extend(struct.pack("<HBBBbbxI", cp, (g.advance.x + 32) >> 6,
                                   w, h, g.bitmap_left, g.bitmap_top - h, len(pixels)))
        raw = bitmap.buffer
        for i in range(0, len(raw), 4):
            pixels.append(sum(((v + 42) // 85) << (2 * j)
                              for j, v in enumerate(raw[i:i+4])))
    return struct.pack("<HBB", len(entries)//12, ascent + descent, descent) + entries + pixels


def main():
    index = bytearray()
    chunks = bytearray()
    assert len(sys.argv) == 3
    for face_id, (name, digest) in enumerate(zip(sys.argv[1:], HASHES)):
        assert hashlib.sha256(Path(name).read_bytes()).hexdigest() == digest
        face = freetype.Face(name)
        for size in SIZES:
            raw = strike(face, size)
            encoded = zlib.compress(raw, 9)
            assert zlib.decompress(encoded) == raw
            index.extend(struct.pack("<HHIII", face_id, size, len(chunks), len(encoded), len(raw)))
            chunks.extend(encoded)
    Path("noto.bin").write_bytes(struct.pack("<I", len(index)//16) + index + chunks)


if __name__ == "__main__":
    main()
