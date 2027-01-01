#!/usr/bin/env python3
"""Create a blank FAT16 SD-card image with the Mos directory tree.

The runtime's mos_mkdir_p() starts at the mount point itself (`mkdir("/sdcard")`
fails with EINVAL inside FatFS), so it returns before creating anything and the
shell logs:

    operation=runtime stage=apps_dir result=create_failed
    operation=registry stage=open path=/sdcard/metalio/e-ink/apps result=missing

The tree therefore has to exist on the card. This writes an image that has it,
so the shell finds an empty (but valid) app library. Directory names are 8.3
short names, which FatFS matches case-insensitively (mos_rt.h uses lowercase
paths).

No third-party modules: the format is hand-built (boot sector, two FATs, fixed
root, one cluster per directory).

    python3 tools/emu/mkfat16.py --size-mb 64 tools/emu/board/sd.img
"""
import argparse
import os
import struct
import sys

SECTOR = 512
SECTORS_PER_CLUSTER = 8          # 4 KiB clusters
RESERVED_SECTORS = 1
NUM_FATS = 2
ROOT_ENTRIES = 512
MEDIA = 0xF8
FAT_EOC = 0xFFFF

# Fixed timestamp (2026-12-14 12:00) so the image is reproducible.
DATE = ((2026 - 1980) << 9) | (12 << 5) | 14
TIME = 12 << 11

ATTR_DIRECTORY = 0x10
ATTR_VOLUME_ID = 0x08

# The tree the firmware expects (os/components/runtime/mos_rt.h).
TREE = {
    "METALIO": ["E-INK"],
    "METALIO/E-INK": ["APPS", "SHARED", "USER"],
}


def split_name(name):
    """Return the 11-byte space-padded short name for a simple 8.3 name."""
    if name in (".", ".."):
        return name.ljust(11).encode("ascii")
    base, dot, ext = name.partition(".")
    if len(base) > 8 or len(ext) > 3 or not base:
        raise ValueError("not an 8.3 name: %r" % name)
    return (base.ljust(8) + ext.ljust(3)).encode("ascii")


def dirent(name, attr, cluster, size=0):
    ent = bytearray(32)
    ent[0:11] = split_name(name)
    ent[11] = attr
    struct.pack_into("<H", ent, 18, DATE)          # access date
    struct.pack_into("<H", ent, 22, TIME)          # write time
    struct.pack_into("<H", ent, 24, DATE)          # write date
    struct.pack_into("<H", ent, 26, cluster & 0xFFFF)
    struct.pack_into("<I", ent, 28, size)
    return bytes(ent)


def geometry(total_sectors):
    root_sectors = (ROOT_ENTRIES * 32 + SECTOR - 1) // SECTOR
    fat_sectors = 1
    while True:
        data_sectors = total_sectors - RESERVED_SECTORS - NUM_FATS * fat_sectors - root_sectors
        clusters = data_sectors // SECTORS_PER_CLUSTER
        needed = ((clusters + 2) * 2 + SECTOR - 1) // SECTOR
        if needed == fat_sectors:
            return root_sectors, fat_sectors, clusters
        fat_sectors = needed


def build(path, size_mb, force):
    if size_mb < 16:
        raise SystemExit("a card smaller than 16 MB is not FAT16-worth modelling")
    if os.path.exists(path) and not force:
        raise SystemExit("%s exists (use --force to overwrite)" % path)

    total_sectors = (size_mb * 1024 * 1024) // SECTOR
    root_sectors, fat_sectors, clusters = geometry(total_sectors)
    first_data = RESERVED_SECTORS + NUM_FATS * fat_sectors + root_sectors

    def cluster_sector(n):
        return first_data + (n - 2) * SECTORS_PER_CLUSTER

    # Allocate one cluster per directory: METALIO, E-INK, then its children.
    dirs = {"METALIO": 2}
    next_free = 3
    dirs["METALIO/E-INK"] = next_free
    next_free += 1
    for child in TREE.get("METALIO/E-INK", []):
        dirs["METALIO/E-INK/" + child] = next_free
        next_free += 1

    fat = bytearray(fat_sectors * SECTOR)
    struct.pack_into("<HH", fat, 0, 0xFFF8, 0xFFFF)
    for cl in dirs.values():
        struct.pack_into("<H", fat, cl * 2, FAT_EOC)

    def cluster_bytes(entries):
        buf = bytearray(SECTORS_PER_CLUSTER * SECTOR)
        for i, ent in enumerate(entries):
            buf[i * 32:(i + 1) * 32] = ent
        return bytes(buf)

    def subdir(path_key, parent_cluster):
        cl = dirs[path_key]
        entries = [
            dirent(".", ATTR_DIRECTORY, cl),
            dirent("..", ATTR_DIRECTORY, parent_cluster or 0),
        ]
        for child in TREE.get(path_key, []):
            entries.append(dirent(child, ATTR_DIRECTORY, dirs[path_key + "/" + child]))
        return cluster_bytes(entries)

    with open(path, "wb") as f:
        f.truncate(total_sectors * SECTOR)

        bs = bytearray(SECTOR)
        bs[0:3] = b"\xEB\x3C\x90"
        bs[3:11] = b"MSWIN4.1"
        struct.pack_into("<HBHBHHBHHHII", bs, 11,
                         SECTOR, SECTORS_PER_CLUSTER, RESERVED_SECTORS, NUM_FATS,
                         ROOT_ENTRIES,
                         total_sectors if total_sectors < 65536 else 0,
                         MEDIA, fat_sectors, 32, 2, 0, 0)
        if total_sectors >= 65536:
            struct.pack_into("<I", bs, 32, total_sectors)
        struct.pack_into("<BBBI", bs, 36, 0x80, 0, 0x29, 0x4D4F5331)   # "MOS1"
        bs[43:54] = b"MOS EMU SD "
        bs[54:62] = b"FAT16   "
        bs[510:512] = b"\x55\xAA"
        f.seek(0)
        f.write(bs)

        for i in range(NUM_FATS):
            f.seek((RESERVED_SECTORS + i * fat_sectors) * SECTOR)
            f.write(fat)

        root = [dirent("METALIO", ATTR_DIRECTORY, dirs["METALIO"])]
        f.seek((RESERVED_SECTORS + NUM_FATS * fat_sectors) * SECTOR)
        f.write(cluster_bytes(root).ljust(root_sectors * SECTOR, b"\x00")[:root_sectors * SECTOR])

        for path_key, cl in sorted(dirs.items(), key=lambda kv: kv[1]):
            parent = dirs.get(path_key.rsplit("/", 1)[0]) if "/" in path_key else None
            f.seek(cluster_sector(cl) * SECTOR)
            f.write(subdir(path_key, parent))

    return total_sectors, fat_sectors, clusters, [k for k in dirs if k]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("path", help="image file to create")
    ap.add_argument("--size-mb", type=int, default=64, help="card size in MB (default 64)")
    ap.add_argument("--force", action="store_true", help="overwrite an existing file")
    args = ap.parse_args()

    total, fat_sectors, clusters, dirs = build(args.path, args.size_mb, args.force)
    print("%s: %d MB FAT16, %d clusters, dirs: %s" % (
        args.path, args.size_mb, clusters, ", ".join(sorted(d for d in dirs if d))))


if __name__ == "__main__":
    main()
