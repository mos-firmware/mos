#!/usr/bin/env python3
"""Scaffold an mOS app that already follows the toolbox conventions.

  python toolbox/new_app.py myapp --name "My App" [--description "..."] [--permissions net,user-read] [--out DIR]

Creates DIR/<id>/ (default ./<id>/) from toolbox/app-template with the id/name
substituted, a starter icon (copied from an existing app), tests/run.sh and .gitignore.
Use --out to scaffold a standalone (third-party) app outside this repo.
"""
import argparse
import os
import re
import shutil
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TEMPLATE = os.path.join(ROOT, "toolbox", "app-template")
ID_RE = re.compile(r"^[a-z][a-z0-9_-]{2,47}$")
PERMISSIONS = {"net", "secrets", "shared-storage", "user-read", "user-write",
               "sd-read", "audio", "microphone", "power", "notify", "vibrate", "tasks"}


def is_inside(path, root):
    try:
        return (os.path.commonpath([os.path.normcase(path), os.path.normcase(root)])
                == os.path.normcase(root))
    except ValueError:
        return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("id")
    parser.add_argument("--name")
    parser.add_argument("--description", default="A Mos app")
    parser.add_argument("--permissions", default="")
    parser.add_argument("--out", help="parent directory for the new app (default: current directory)")
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()

    app_id = args.id
    if not ID_RE.match(app_id):
        sys.exit("id must be a lowercase letter followed by a-z0-9_- (3-48 chars)")
    permissions = [p.strip() for p in args.permissions.split(",") if p.strip()]
    for permission in permissions:
        if permission not in PERMISSIONS:
            sys.exit(f"unknown permission: {permission}")
    name = args.name or app_id.replace("-", " ").title()

    out_dir = os.path.abspath(args.out) if args.out else os.getcwd()
    target = os.path.join(out_dir, app_id)
    if os.path.exists(target) and not args.force:
        sys.exit(f"{target} exists (use --force to overwrite)")
    if os.path.exists(target):
        shutil.rmtree(target)

    values = {"ID": app_id, "NAME": name, "DESCRIPTION": args.description}
    for base, _, files in os.walk(TEMPLATE):
        for filename in files:
            source = os.path.join(base, filename)
            rel = os.path.relpath(source, TEMPLATE)
            rel = rel.replace("{{ID}}", app_id)
            if rel.endswith(".template"):
                rel = rel[:-len(".template")]
            destination = os.path.join(target, rel)
            os.makedirs(os.path.dirname(destination), exist_ok=True)
            with open(source, encoding="utf-8") as handle:
                text = handle.read()
            for key, value in values.items():
                text = text.replace("{{" + key + "}}", value)
            if rel == "manifest.json" and permissions:
                import json
                manifest = json.loads(text)
                manifest["permissions"] = permissions
                text = json.dumps(manifest, ensure_ascii=False, indent=2) + "\n"
            with open(destination, "w", encoding="utf-8", newline="\n") as handle:
                handle.write(text)

    icon_source = os.path.join(ROOT, "toolbox", "starter-icon.png")
    if os.path.isfile(icon_source):
        shutil.copyfile(icon_source, os.path.join(target, "icon.png"))
    else:
        print("note: no starter icon found; add a 1-bit 90x90 icon.png")

    run_sh = os.path.join(target, "tests", "run.sh")
    if os.path.isfile(run_sh):
        os.chmod(run_sh, 0o755)

    shown = os.path.relpath(target, ROOT) if is_inside(target, ROOT) else target
    print(f"created {shown}")
    print("next: edit app.c and manifest.json, then run")
    print(f"  python toolbox/check_app.py {shown}")
    if args.out:
        print(f"  sdk/build_app.sh -a {target} -n {app_id}")
        print(f"  python tools/mospkg/mospkg.py pack {target}")


if __name__ == "__main__":
    main()
