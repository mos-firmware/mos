#!/usr/bin/env python3
"""Provision a fresh emulator board + FAT image for the P3-12 journey.

The real Flashcards 0.3 .mospkg is validated and copied into
metalio/e-ink/apps/flashcards.mospkg on a fresh FAT16 card image. On boot the
normal runtime installer (mos_runtime_init -> install_pending) installs it,
writes .enabled and the registry sees the declared create-flashcard-draft
handler. No app code is compiled into the OS.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import zipfile


def validate_package(path, expected_version):
    with zipfile.ZipFile(path) as archive:
        names = set(archive.namelist())
        if "manifest.json" not in names:
            raise SystemExit("package has no manifest.json: %s" % path)
        manifest = json.loads(archive.read("manifest.json").decode("utf-8"))
        if manifest.get("id") != "flashcards":
            raise SystemExit("package id is %r, expected flashcards" % manifest.get("id"))
        if manifest.get("version") != expected_version:
            raise SystemExit("package version is %r, expected %s" %
                             (manifest.get("version"), expected_version))
        if manifest.get("abiVersion") != 2:
            raise SystemExit("package abiVersion is %r, expected 2" % manifest.get("abiVersion"))
        intents = manifest.get("intents")
        if not isinstance(intents, list) or "create-flashcard-draft" not in intents:
            raise SystemExit("package does not declare create-flashcard-draft intent")
        perms = manifest.get("permissions")
        if not isinstance(perms, list) or "user-read" not in perms:
            raise SystemExit("package does not declare user-read permission")
        entry = manifest.get("entry")
        if not entry or entry not in names:
            raise SystemExit("package entry %r is missing from the archive" % entry)
        elf = archive.read(entry)
        if elf[:4] != b"\x7fELF":
            raise SystemExit("package entry is not an ELF: %s" % entry)
        if manifest.get("size") is not None and manifest["size"] != len(elf):
            raise SystemExit("package entry size does not match manifest")
        if manifest.get("sha256") is not None:
            digest = hashlib.sha256(elf).hexdigest()
            if digest != manifest["sha256"]:
                raise SystemExit("package entry sha256 does not match manifest")
        return manifest, entry, len(elf), hashlib.sha256(open(path, "rb").read()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mospkg", required=True, help="real flashcards .mospkg file")
    parser.add_argument("--sd", required=True, help="output FAT16 sd.img path")
    parser.add_argument("--tree", required=True, help="host directory packed as the card root")
    parser.add_argument("--size-mb", type=int, default=64, help="card image size (default 64)")
    parser.add_argument("--version", default="0.3.0", help="required Flashcards version")
    args = parser.parse_args()

    if not os.path.isfile(args.mospkg):
        raise SystemExit("mospkg not found: %s" % args.mospkg)
    manifest, entry, elf_size, pkg_sha = validate_package(args.mospkg, args.version)

    if os.path.exists(args.tree) and os.listdir(args.tree):
        raise SystemExit("tree must be new or empty; existing files are preserved")
    if os.path.exists(args.sd):
        raise SystemExit("sd image already exists; choose a fresh output path")
    dirs = [
        "metalio",
        "metalio/e-ink",
        "metalio/e-ink/apps",
        "metalio/e-ink/shared",
        "metalio/e-ink/user",
        "metalio/e-ink/books",
        "metalio/e-ink/catalog",
    ]
    for rel in dirs:
        os.makedirs(os.path.join(args.tree, rel), exist_ok=True)
    with open(os.path.join(args.tree, "metalio/e-ink/.p312-fixture"), "x") as marker:
        marker.write("isolated-reader-flashcards-test-v1\n")
    package_dst = os.path.join(args.tree, "metalio/e-ink/apps/flashcards.mospkg")
    shutil.copyfile(args.mospkg, package_dst)

    emu_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    mkfat_tree = os.path.join(emu_dir, "mkfat_tree.py")
    os.makedirs(os.path.dirname(os.path.abspath(args.sd)), exist_ok=True)
    subprocess.check_call([sys.executable, mkfat_tree,
                           "--size-mb", str(args.size_mb),
                           args.tree, args.sd])
    print("provisioned %s: flashcards %s entry=%s ELF=%d B package_sha256=%s" %
          (args.sd, manifest["version"], entry, elf_size, pkg_sha))


if __name__ == "__main__":
    main()
