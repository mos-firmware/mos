#!/usr/bin/env python3
"""Pack a local directory into a FAT16 SD-card image, with long file names.

mkfat16.py only writes 8.3 directory names, so it cannot hold the 64-character
saved-firmware copies (<sha256>.bin) the firmware host and recovery app use.
This writer adds VFAT long-name entries and arbitrary files, for emulator tests:

    python3 tools/emu/mkfat_tree.py --size-mb 64 --force tree/ sd.img

Same geometry as mkfat16.py (4 KiB clusters). No third-party modules.
"""
import argparse
import os
import struct

SECTOR = 512
SECTORS_PER_CLUSTER = 8
CLUSTER = SECTOR * SECTORS_PER_CLUSTER
RESERVED_SECTORS = 1
NUM_FATS = 2
ROOT_ENTRIES = 512
MEDIA = 0xF8
FAT_EOC = 0xFFFF
DATE = ((2026 - 1980) << 9) | (12 << 5) | 16
TIME = 12 << 11
ATTR_DIRECTORY = 0x10
ATTR_LFN = 0x0F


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


def lfn_checksum(short):
    total = 0
    for byte in short:
        total = (((total & 1) << 7) + (total >> 1) + byte) & 0xFF
    return total


def short_alias(name, taken):
    """Unique uppercase 8.3 alias for a long name."""
    base, dot, ext = name.upper().rpartition(".") if "." in name else (name.upper(), "", "")
    clean = lambda s: "".join(c for c in s if c.isalnum() or c in "_-")
    base, ext = clean(base), clean(ext)[:3]
    for n in range(1, 1000):
        tail = "~%d" % n
        alias = (base[:8 - len(tail)] + tail).ljust(8) + ext.ljust(3)
        if alias not in taken:
            taken.add(alias)
            return alias.encode("ascii")
    raise ValueError("no alias for " + name)


def needs_lfn(name):
    """True unless the name is a plain 8.3 name (FatFS matches its case-insensitively)."""
    base, dot, ext = name.partition(".")
    plain = all(c.isalnum() or c in "_-" for c in base + ext)
    return not plain or not base or len(base) > 8 or len(ext) > 3 or "." in ext


def short_plain(name):
    base, dot, ext = name.upper().partition(".")
    return base.ljust(8).encode("ascii") + ext.ljust(3).encode("ascii")


def lfn_entries(name, short):
    chars = [ord(c) for c in name] + [0]
    while len(chars) % 13:
        chars.append(0xFFFF)
    parts = [chars[i:i + 13] for i in range(0, len(chars), 13)]
    check = lfn_checksum(short)
    entries = []
    for index in range(len(parts), 0, -1):
        part = parts[index - 1]
        ent = bytearray(32)
        ent[0] = index | (0x40 if index == len(parts) else 0)
        ent[11] = ATTR_LFN
        ent[13] = check
        for slot, offset in enumerate([1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30]):
            struct.pack_into("<H", ent, offset, part[slot])
        entries.append(bytes(ent))
    return entries


def short_entry(short, attr, cluster, size):
    ent = bytearray(32)
    ent[0:11] = short
    ent[11] = attr
    struct.pack_into("<H", ent, 18, DATE)
    struct.pack_into("<H", ent, 22, TIME)
    struct.pack_into("<H", ent, 24, DATE)
    struct.pack_into("<H", ent, 26, cluster & 0xFFFF)
    struct.pack_into("<I", ent, 28, size)
    return bytes(ent)


class Image:
    def __init__(self, total_sectors):
        self.root_sectors, self.fat_sectors, self.clusters = geometry(total_sectors)
        self.total_sectors = total_sectors
        self.first_data = RESERVED_SECTORS + NUM_FATS * self.fat_sectors + self.root_sectors
        self.fat = bytearray(self.fat_sectors * SECTOR)
        struct.pack_into("<HH", self.fat, 0, 0xFFF8, 0xFFFF)
        self.next_free = 2
        self.data = {}  # cluster -> bytes

    def alloc(self, payload):
        count = max(1, (len(payload) + CLUSTER - 1) // CLUSTER)
        first = self.next_free
        if first + count > self.clusters + 2:
            raise SystemExit("card image too small")
        self.next_free += count
        for i in range(count):
            cl = first + i
            struct.pack_into("<H", self.fat, cl * 2, FAT_EOC if i == count - 1 else cl + 1)
            self.data[cl] = payload[i * CLUSTER:(i + 1) * CLUSTER].ljust(CLUSTER, b"\x00")
        return first

    def directory(self, host_path):
        """Entries for one directory: 32-byte records, and (path, short) for subdirectories."""
        taken = set()
        entries = []
        for name in sorted(os.listdir(host_path)):
            full = os.path.join(host_path, name)
            if needs_lfn(name):
                short = short_alias(name, taken)
                entries.extend(lfn_entries(name, short))
            else:
                short = short_plain(name)
                taken.add(short.decode("ascii"))
            if os.path.isdir(full):
                entries.append((full, short))  # placeholder, resolved below
            else:
                payload = open(full, "rb").read()
                cl = self.alloc(payload) if payload else 0
                entries.append(short_entry(short, 0x20, cl, len(payload)))
        return entries


def pack(image, host_path, parent_cluster, is_root):
    """Write host_path as a directory; return its first cluster (0 for root)."""
    entries = image.directory(host_path)
    # Children need their own cluster first so entries can point at them.
    resolved = []
    pending = []
    for ent in entries:
        if isinstance(ent, tuple):
            pending.append(len(resolved))
        resolved.append(ent)
    own = None if is_root else image.alloc(b"\x00" * CLUSTER)
    for index in pending:
        child_path, short = resolved[index]
        child = pack(image, child_path, own if own is not None else 0, False)
        resolved[index] = short_entry(short, ATTR_DIRECTORY, child, 0)
    if is_root:
        payload = b"".join(resolved)
        if len(payload) > ROOT_ENTRIES * 32:
            raise SystemExit("root directory too large")
        return payload
    dots = [short_entry(b".".ljust(11), ATTR_DIRECTORY, own, 0),
            short_entry(b"..".ljust(11), ATTR_DIRECTORY, parent_cluster, 0)]
    payload = b"".join(dots + resolved)
    # Re-point the directory's own chain at enough clusters for its entries.
    count = max(1, (len(payload) + CLUSTER - 1) // CLUSTER)
    if count > 1:
        raise SystemExit("directory too large for one cluster: " + host_path)
    image.data[own] = payload.ljust(CLUSTER, b"\x00")
    return own


def build(tree, path, size_mb):
    total_sectors = size_mb * 1024 * 1024 // SECTOR
    image = Image(total_sectors)
    root = pack(image, tree, 0, True)
    with open(path, "wb") as f:
        f.truncate(total_sectors * SECTOR)
        bs = bytearray(SECTOR)
        bs[0:3] = b"\xEB\x3C\x90"
        bs[3:11] = b"MSWIN4.1"
        struct.pack_into("<HBHBHHBHHHII", bs, 11, SECTOR, SECTORS_PER_CLUSTER, RESERVED_SECTORS, NUM_FATS,
                         ROOT_ENTRIES, total_sectors if total_sectors < 65536 else 0, MEDIA,
                         image.fat_sectors, 32, 2, 0, 0)
        if total_sectors >= 65536:
            struct.pack_into("<I", bs, 32, total_sectors)
        struct.pack_into("<BBBI", bs, 36, 0x80, 0, 0x29, 0x4D4F5332)
        bs[43:54] = b"MOS TEST SD "[:11]
        bs[54:62] = b"FAT16   "
        bs[510:512] = b"\x55\xAA"
        f.write(bs)
        for i in range(NUM_FATS):
            f.seek((RESERVED_SECTORS + i * image.fat_sectors) * SECTOR)
            f.write(image.fat)
        f.seek((RESERVED_SECTORS + NUM_FATS * image.fat_sectors) * SECTOR)
        f.write(root.ljust(image.root_sectors * SECTOR, b"\x00"))
        for cl, payload in sorted(image.data.items()):
            f.seek((image.first_data + (cl - 2) * SECTORS_PER_CLUSTER) * SECTOR)
            f.write(payload)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("tree", help="directory whose contents become the card root")
    ap.add_argument("path", help="image file to create")
    ap.add_argument("--size-mb", type=int, default=64)
    ap.add_argument("--force", action="store_true")
    args = ap.parse_args()
    if args.size_mb < 16:
        raise SystemExit("a card smaller than 16 MB is not FAT16-worth modelling")
    if os.path.exists(args.path) and not args.force:
        raise SystemExit("%s exists (use --force to overwrite)" % args.path)
    build(args.tree, args.path, args.size_mb)
    print("wrote", args.path)


if __name__ == "__main__":
    main()
