#!/usr/bin/env python3
"""Trim an EFNT font pack to what the native reader uses.

The stock pack (vendor/main/assets/fonts/font.fontpack, 4,985,431 B) is 49.5% size
30 at 4 bits per pixel, which only the vendor's own UI asks for. mOS's reader
requests 2 bpp only (reader_engine.cpp), so a reader pack keeps that and drops the
rest. With no font_data partition the whole pack is held in PSRAM, so the saving
is both memory and SD load time.

    python3 tools/firmware/trim_fontpack.py vendor/main/assets/fonts/font.fontpack font.fontpack
    python3 tools/firmware/trim_fontpack.py in.fontpack out.fontpack --bpp 2 --sizes 18,25,28,30,36

Format (font_loader.h): 32-byte header, then 16-byte index entries sorted by
key = (codepoint << 32) | (size << 16) | bpp, then glyph blobs. Glyph bytes are
copied unchanged. The output is checked against the input before it is written.
"""
import argparse
import struct
import sys
from pathlib import Path

HEADER = struct.Struct("<4sHHIQQI")
ENTRY = struct.Struct("<QIHH")


def read_pack(data):
    magic, version, flags, total, index_off, data_off, _ = HEADER.unpack_from(data, 0)
    if magic != b"EFNT" or version != 1 or flags != 0:
        raise ValueError("not an EFNT version 1 pack")
    if index_off < HEADER.size or index_off + total * ENTRY.size > data_off or data_off > len(data):
        raise ValueError("corrupt header bounds")
    entries = []
    previous = -1
    for i in range(total):
        key, offset, size, _ = ENTRY.unpack_from(data, index_off + i * ENTRY.size)
        if key <= previous:
            raise ValueError("index is not strictly sorted")
        previous = key
        if size < 10 or offset < data_off or offset + size > len(data):
            raise ValueError("glyph %d out of bounds" % i)
        entries.append((key, bytes(data[offset:offset + size])))
    return entries


def build_pack(entries):
    count = len(entries)
    data_off = HEADER.size + count * ENTRY.size
    index = bytearray()
    blobs = bytearray()
    for key, blob in entries:
        if data_off + len(blobs) > 0xFFFFFFFF or len(blob) > 0xFFFF:
            raise ValueError("pack too large for the format")
        index += ENTRY.pack(key, data_off + len(blobs), len(blob), 0)
        blobs += blob
    return HEADER.pack(b"EFNT", 1, 0, count, HEADER.size, data_off, 0) + bytes(index) + bytes(blobs)


def trim(data, bpp, sizes):
    kept = [(k, b) for k, b in read_pack(data)
            if (k & 0xFFFF) in bpp and (not sizes or ((k >> 16) & 0xFFFF) in sizes)]
    if not kept:
        raise ValueError("nothing left to keep")
    return build_pack(kept), kept


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input", type=Path)
    ap.add_argument("output", type=Path)
    ap.add_argument("--bpp", default="2", help="comma-separated bit depths to keep (default 2)")
    ap.add_argument("--sizes", default="", help="comma-separated sizes to keep (default all)")
    opts = ap.parse_args()
    bpp = {int(v) for v in opts.bpp.split(",")}
    sizes = {int(v) for v in opts.sizes.split(",") if v}
    source = opts.input.read_bytes()
    out, kept = trim(source, bpp, sizes)
    # Check: every kept glyph reads back identically through a fresh parse.
    again = dict(read_pack(out))
    original = dict(read_pack(source))
    if len(again) != len(kept) or any(again[k] != original[k] for k, _ in kept):
        raise SystemExit("verification failed; nothing written")
    opts.output.write_bytes(out)
    print("%s: %d -> %d glyphs, %d -> %d bytes (%.1f%%)" % (
        opts.output, len(original), len(kept), len(source), len(out), 100 * len(out) / len(source)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
