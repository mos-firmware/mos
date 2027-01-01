#!/usr/bin/env python3
"""Serve mOS app and firmware updates to a device on the same Wi-Fi network (test and home use).

The device's updater (os/components/runtime/mos_update.c) finds this server by a
UDP broadcast, reads the app list, and downloads any package whose bytes differ
from the copy in its SD catalog (metalio/e-ink/catalog). Add app then offers
Install / Update. Plain HTTP, so the device only accepts it from a private
(home network) address.

    python tools/update-server.py --dir build/apphooks-20261220 [--port 8765]

Protocol (all plain text):
  UDP  :8766   "mos-update?"  ->  "mos-update 1 <http port>"   (reply to sender)
  GET  /mos/apps.txt          ->  "mos-apps 1" then one line per package:
                                  "<id> <version> <size> <sha256> <id>.mospkg"
  GET  /mos/apps/<id>.mospkg  ->  the package bytes
  GET  /mos/firmware.txt      ->  "mos-firmware 1" then, when the folder holds an mOS
                                  image (*.bin with project mos_core), one line for the
                                  newest file in the folder (by modified time; to
                                  offer an older build again, touch its file):
                                  "<elf sha256> <size> <file sha256> <tag> mos-wifi-<elf12>.bin"
  GET  /mos/firmware/<file>   ->  the image; honours "Range: bytes=a-b" (206), because
                                  the device reads it in pieces under its 1 MB cap
The device installs a firmware only when its ELF hash differs from the running mOS,
and only after the user confirms it in Settings > Software update.
The folder is re-read on every request, so dropping a new package in is enough.
Only the newest version of each app id is listed.
"""
import argparse
import hashlib
import http.server
import json
import os
import re
import socket
import socketserver
import threading
import time
import zipfile

DISCOVERY_PORT = 8766
ID_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{0,46}$")
VERSION_RE = re.compile(r"^[0-9A-Za-z.+-]{1,15}$")
MAX_PACKAGE = 1024 * 1024  # the device's HTTP response cap


def version_key(version):
    return [int(p) if p.isdigit() else p for p in re.split(r"[.+-]", version)]


def scan(folder):
    """Return {id: (version, size, sha256, path)} for the newest valid package per id."""
    found = {}
    for name in sorted(os.listdir(folder)):
        if not name.endswith(".mospkg"):
            continue
        path = os.path.join(folder, name)
        try:
            with zipfile.ZipFile(path) as z:
                manifest = json.loads(z.read("manifest.json"))
            data = open(path, "rb").read()
        except (OSError, KeyError, ValueError, zipfile.BadZipFile) as e:
            print(f"skip {name}: {e}", flush=True)
            continue
        app_id, version = manifest.get("id", ""), manifest.get("version", "")
        if not ID_RE.match(app_id) or not VERSION_RE.match(version):
            print(f"skip {name}: bad id/version", flush=True)
            continue
        if len(data) > MAX_PACKAGE:
            print(f"skip {name}: {len(data)} bytes is over the 1 MB Wi-Fi limit; use USB", flush=True)
            continue
        entry = (version, len(data), hashlib.sha256(data).hexdigest(), path)
        if app_id not in found or version_key(version) > version_key(found[app_id][0]):
            found[app_id] = entry
    return found




def firmware(folder):
    """Newest mOS image in folder: (elf_sha, size, file_sha, tag, name, path, stamp), or None."""
    best = None
    for name in sorted(os.listdir(folder)):
        if not name.endswith(".bin"):
            continue
        path = os.path.join(folder, name)
        try:
            data = open(path, "rb").read()
        except OSError:
            continue
        desc = data[0x20:0x20 + 256]
        if len(desc) < 176 or desc[:4] != bytes.fromhex("3254cdab") or data[0] != 0xE9:
            continue
        cstr = lambda b: b.split(b"\0")[0].decode("ascii", "replace")
        if cstr(desc[48:80]) != "mos_core":
            continue
        # The newest file put in the folder wins, and its time is the label.
        # The image's own build time is not used: an incremental build keeps
        # the time of the last full one, so it can look older than it is.
        stamp = time.strftime("%Y%m%d-%H%M", time.localtime(os.path.getmtime(path)))
        elf = desc[144:176].hex()
        # The tag carries the file's name so the device can tell builds apart:
        # mOS-20261220-2250+hl-20261221 for mos-hl-20261221.bin (max 32 chars).
        tag = f"mOS-{stamp}"
        label = re.sub(r"[^0-9A-Za-z._-]", "", re.sub(r"^mos-", "", name[:-4], flags=re.I))
        if label:
            tag = f"{tag}+{label}"[:32]
        entry = (elf, len(data), hashlib.sha256(data).hexdigest(), tag,
                 f"mos-wifi-{elf[:12]}.bin", path, stamp)
        if best is None or stamp > best[6]:
            best = entry
    return best


def lan_addresses():
    """Home-network IPv4 addresses, 192.168.* first (VPN and WSL adapters last)."""
    try:
        addrs = socket.gethostbyname_ex(socket.gethostname())[2]
    except OSError:
        addrs = []
    addrs = [a for a in addrs if not a.startswith(("127.", "169.254."))]
    return sorted(set(addrs), key=lambda a: (not a.startswith("192.168."), a)) or ["127.0.0.1"]


def discovery(http_port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("", DISCOVERY_PORT))
    reply = f"mos-update 1 {http_port}".encode()
    while True:
        data, addr = sock.recvfrom(256)
        if data.strip() == b"mos-update?":
            sock.sendto(reply, addr)
            print(f"discovery from {addr[0]}", flush=True)


FONT_FILES = ("OFL.txt", "noto.bin")


def font_index(folder):
    """Only offer a complete staged pair. Hash incrementally, even for large packs."""
    lines = ["mos-fonts 1"]
    for name in FONT_FILES:
        path = os.path.join(folder, "fonts", name)
        try:
            with open(path, "rb") as src:
                digest = hashlib.sha256()
                for block in iter(lambda: src.read(131072), b""):
                    digest.update(block)
                size = src.tell()
        except OSError:
            return None
        if not 0 < size <= 0x7fffffff:
            return None
        lines.append(f"{size} {digest.hexdigest()}")
    return ("\n".join(lines) + "\n").encode()


def make_handler(folder):
    class Handler(http.server.BaseHTTPRequestHandler):
        def send_bytes(self, code, body, ctype="text/plain; charset=utf-8"):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path == "/mos/fonts.txt":
                index = font_index(folder)
                return self.send_bytes(200, index) if index else self.send_bytes(404, b"")
            vector = re.fullmatch(r"/mos/vector/([A-Za-z0-9]{1,43}\.(?:ttf|otf))(\.txt)?", self.path)
            if vector and vector.group(2):
                try:
                    with open(os.path.join(folder, "fonts", vector.group(1)), "rb") as src:
                        digest = hashlib.sha256()
                        for block in iter(lambda: src.read(131072), b""):
                            digest.update(block)
                        return self.send_bytes(200, f"{src.tell()} {digest.hexdigest()}".encode())
                except OSError:
                    return self.send_bytes(404, b"")
            if vector or self.path.startswith("/mos/fonts/"):
                name = vector.group(1) if vector else self.path[len("/mos/fonts/"):]
                if not vector and name not in FONT_FILES:
                    return self.send_bytes(404, b"")
                try:
                    src = open(os.path.join(folder, "fonts", name), "rb")
                except OSError:
                    return self.send_bytes(404, b"")
                with src:
                    size = os.fstat(src.fileno()).st_size
                    r = re.fullmatch(r"bytes=(\d{1,10})-(\d{1,10})", self.headers.get("Range", ""))
                    if not r:
                        return self.send_bytes(416, b"range required")
                    start, end = map(int, r.groups())
                    if not start <= end < size or end - start >= 131072:
                        return self.send_bytes(416, b"invalid range")
                    src.seek(start)
                    body = src.read(end - start + 1)
                    self.send_response(206)
                    self.send_header("Content-Type", "application/octet-stream")
                    self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    return self.wfile.write(body)
            apps = scan(folder)
            if self.path == "/mos/apps.txt":
                lines = ["mos-apps 1"]
                for app_id, (version, size, sha, _) in sorted(apps.items()):
                    lines.append(f"{app_id} {version} {size} {sha} {app_id}.mospkg")
                return self.send_bytes(200, ("\n".join(lines) + "\n").encode())
            if self.path == "/mos/firmware.txt":
                fw = firmware(folder)
                lines = ["mos-firmware 1"] + ([" ".join(str(x) for x in fw[:5])] if fw else [])
                return self.send_bytes(200, ("\n".join(lines) + "\n").encode())
            m = re.match(r"^/mos/firmware/(mos-wifi-[0-9a-f]{12}\.bin)$", self.path)
            if m:
                fw = firmware(folder)
                if fw and fw[4] == m.group(1):
                    return self.send_range(open(fw[5], "rb").read())
            m = re.match(r"^/mos/apps/([a-z0-9._-]+)\.mospkg$", self.path)
            if m and m.group(1) in apps:
                with open(apps[m.group(1)][3], "rb") as f:
                    return self.send_bytes(200, f.read(), "application/octet-stream")
            self.send_bytes(404, b"not found\n")

        def send_range(self, data):
            r = re.match(r"^bytes=(\d+)-(\d+)$", self.headers.get("Range", ""))
            if not r:
                return self.send_bytes(200, data, "application/octet-stream")
            a, b = int(r.group(1)), min(int(r.group(2)), len(data) - 1)
            if a > b:
                return self.send_bytes(416, b"bad range\n")
            self.send_response(206)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Range", f"bytes {a}-{b}/{len(data)}")
            self.send_header("Content-Length", str(b - a + 1))
            self.end_headers()
            self.wfile.write(data[a:b + 1])

        def log_message(self, fmt, *a):
            print(f"{self.client_address[0]} {fmt % a}", flush=True)

    return Handler


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dir", required=True, help="folder holding .mospkg files")
    ap.add_argument("--port", type=int, default=8765)
    args = ap.parse_args()
    folder = os.path.abspath(args.dir)

    Handler = make_handler(folder)
    threading.Thread(target=discovery, args=(args.port,), daemon=True).start()
    socketserver.ThreadingTCPServer.allow_reuse_address = True
    with socketserver.ThreadingTCPServer(("", args.port), Handler) as srv:
        apps = scan(folder)
        addrs = lan_addresses()
        print(f"mOS update server on http://{addrs[0]}:{args.port}/mos/apps.txt", flush=True)
        if len(addrs) > 1:
            print(f"  (other addresses: {', '.join(addrs[1:])})", flush=True)
        print("  The device finds this server by itself on the same Wi-Fi. If it cannot,", flush=True)
        print("  allow Python through Windows Firewall and VPN local-network sharing.", flush=True)
        print(f"{len(apps)} app(s) from {folder}:", flush=True)
        for app_id, (version, size, _, _) in sorted(apps.items()):
            print(f"  {app_id} {version} ({size} bytes)", flush=True)
        fw = firmware(folder)
        print(f"firmware: {fw[3]} ({fw[1]} bytes, elf {fw[0][:12]}) from {os.path.basename(fw[5])}"
              if fw else "firmware: none (put an mOS .bin in the folder to offer one)", flush=True)
        srv.serve_forever()


if __name__ == "__main__":
    main()
