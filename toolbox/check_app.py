#!/usr/bin/env python3
"""Validate an mOS app against the toolbox conventions.

  python toolbox/check_app.py apps/<id> [--build] [--test]

Checks the manifest, icon, docs, source permissions and git hygiene. --build/--test run
sdk/build_app.sh and tests/run.sh (Linux only). Exit 1 on any error.
"""
import argparse
import json
import os
import re
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SEMVER = re.compile(r"^(0|[1-9]\d{0,5})\.(0|[1-9]\d{0,5})\.(0|[1-9]\d{0,5})$")
ID_RE = re.compile(r"^[a-z][a-z0-9_-]{2,47}$")
PERMISSIONS = {"net", "secrets", "shared-storage", "user-read", "user-write",
               "sd-read", "audio", "microphone", "power", "notify", "vibrate", "tasks"}

errors = []
warnings = []


def is_inside(path, root):
    try:
        return (os.path.commonpath([os.path.normcase(path), os.path.normcase(root)])
                == os.path.normcase(root))
    except ValueError:
        return False


def fail(message):
    errors.append(message)


def warn(message):
    warnings.append(message)


def read_png(path):
    with open(path, "rb") as handle:
        head = handle.read(33)
    if head[:8] != b"\x89PNG\r\n\x1a\n":
        return None
    width, height = struct.unpack(">II", head[16:24])
    bit_depth, color_type = head[24], head[25]
    return width, height, bit_depth, color_type


def read_sources(app_dir):
    text = []
    for base, _, files in os.walk(app_dir):
        parts = base.split(os.sep)
        if any(part in parts for part in ("build", "tests", "test", "host", "mock", "sim", "tools")):
            continue
        for name in files:
            if name.endswith((".c", ".h", ".py")):
                with open(os.path.join(base, name), encoding="utf-8", errors="replace") as handle:
                    text.append(handle.read())
    return "\n".join(text)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app_dir")
    parser.add_argument("--build", action="store_true")
    parser.add_argument("--test", action="store_true")
    args = parser.parse_args()

    app_dir = os.path.abspath(args.app_dir)
    app_id = os.path.basename(app_dir)
    if not os.path.isdir(app_dir):
        sys.exit(f"no such app: {app_dir}")

    # manifest
    manifest_path = os.path.join(app_dir, "manifest.json")
    manifest = {}
    if not os.path.isfile(manifest_path):
        fail("manifest.json missing")
    else:
        try:
            with open(manifest_path, encoding="utf-8") as handle:
                manifest = json.load(handle)
        except json.JSONDecodeError as exc:
            fail(f"manifest.json invalid JSON: {exc}")
    if manifest:
        if manifest.get("id") != app_id:
            fail(f"manifest id '{manifest.get('id')}' != directory '{app_id}'")
        if not ID_RE.match(str(manifest.get("id", ""))):
            fail("id must be lowercase a-z0-9_- starting with a letter")
        for key in ("name", "nameEn", "description", "descriptionEn"):
            if not manifest.get(key):
                fail(f"manifest.{key} is required")
        if not SEMVER.match(str(manifest.get("version", ""))):
            fail("version must be major.minor.patch")
        if manifest.get("abiVersion") != 2:
            fail("abiVersion must be 2")
        entry = str(manifest.get("entry", ""))
        if not entry.endswith(".elf") or os.path.isabs(entry) or ".." in entry:
            fail("entry must be a relative .elf path")
        permissions = manifest.get("permissions", [])
        if not isinstance(permissions, list):
            fail("permissions must be a list")
        for permission in permissions:
            if permission not in PERMISSIONS:
                fail(f"unknown permission '{permission}'")

    # icon
    icon = os.path.join(app_dir, "icon.png")
    if not os.path.isfile(icon):
        fail("icon.png missing")
    else:
        info = read_png(icon)
        if info is None:
            fail("icon.png is not a PNG")
        else:
            width, height, depth, color = info
            if (width, height) not in ((90, 90), (128, 128)):
                fail(f"icon must be 90x90 or 128x128, is {width}x{height}")
            if color not in (0, 3, 4, 6) or (color in (4, 6) and depth != 8):
                warn("icon should be 1-bit or grayscale with alpha (RGB color works but is unnecessary)")

    # docs and tests
    if not os.path.isfile(os.path.join(app_dir, "README.md")):
        fail("README.md missing (limits, ABI gaps, device test plan, licenses)")
    test_dirs = [os.path.join(app_dir, "tests"), os.path.join(app_dir, "test")]
    has_runner = any(os.path.isfile(os.path.join(d, name))
                     for d in test_dirs if os.path.isdir(d)
                     for name in os.listdir(d) if name.endswith(".sh"))
    if not has_runner:
        warn("no host test runner (tests/run.sh)")
    sources = read_sources(app_dir)
    if not sources.strip():
        fail("no C sources found")
    if "mos_app_main" not in sources:
        fail("no mos_app_main entry point")
    if "http_request" in sources and "net" not in manifest.get("permissions", []):
        fail("uses network but does not declare the 'net' permission")
    if "secret_" in sources and "secrets" not in manifest.get("permissions", []):
        fail("uses secrets but does not declare the 'secrets' permission")
    if ("user/" in sources or '"user/' in sources) and not (
            {"user-read", "user-write"} & set(manifest.get("permissions", []))):
        warn("mentions user/ paths without a user-* permission")
    if "MOS_HAS_FIELD" not in sources:
        warn("no MOS_HAS_FIELD checks; new ABI fields must be feature-detected")

    # git hygiene (only meaningful for an app inside this repository)
    inside_repo = is_inside(app_dir, ROOT)
    if inside_repo:
        try:
            tracked = subprocess.run(["git", "-C", ROOT, "ls-files", app_dir],
                                     capture_output=True, text=True, check=False).stdout.splitlines()
            for path in tracked:
                if path.endswith((".elf", ".mospkg")):
                    fail(f"artifact tracked by git: {os.path.relpath(path, ROOT)}")
        except OSError:
            warn("git not available; skipped artifact check")

    # optional build/test (Linux only)
    if args.build:
        result = subprocess.run(["bash", os.path.join(ROOT, "sdk", "build_app.sh"),
                                 "-a", app_dir, "-W"], check=False)
        if result.returncode != 0:
            fail("build failed")
    if args.test:
        run_sh = os.path.join(app_dir, "tests", "run.sh")
        if os.path.isfile(run_sh):
            env = dict(os.environ)
            env.setdefault("MOS_SDK", os.path.join(ROOT, "sdk"))
            result = subprocess.run(["sh", run_sh], check=False, env=env)
            if result.returncode != 0:
                fail("host test failed")
        else:
            warn("no tests/run.sh to run")

    for message in warnings:
        print(f"WARN  {message}")
    for message in errors:
        print(f"FAIL  {message}")
    if errors:
        print(f"check_app: {len(errors)} error(s), {len(warnings)} warning(s)")
        return 1
    print(f"check_app: OK ({len(warnings)} warning(s))")
    return 0


if __name__ == "__main__":
    sys.exit(main())
