#!/usr/bin/env python3
"""Run device.py against a fake device: a pty for the cable, a small web server for the files. Linux or macOS."""
import http.server
import json
import os
import pty
import re
import subprocess
import sys
import tempfile
import threading
import tty
import urllib.parse
from pathlib import Path

TOOL = Path(__file__).with_name("device.py")
files = {"/firmwares/Old.bin": b"old"}
state = {"on": False, "seen": 0, "damage": False, "wifi": True}


class Web(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def reply(self, code, body):
        self.send_response(code)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urllib.parse.urlsplit(self.path)
        q = dict(urllib.parse.parse_qsl(url.query))
        if not state["on"] or q["k"] != "4821":
            return self.reply(401, b"code needed\n")
        path = q["path"]
        if url.path == "/api/list":
            here = [{"n": p.rsplit("/", 1)[1], "d": 0, "s": len(b)} for p, b in files.items()
                    if p.rsplit("/", 1)[0] == path.rstrip("/")]
            return self.reply(200, json.dumps({"path": path, "free": 5, "total": 9, "trunc": 0, "entries": here}).encode())
        if url.path == "/api/put":
            files[path] = self.rfile.read(int(self.headers["Content-Length"]))
            if state["damage"]:
                files[path] = files[path][:-1] + b"?"
            return self.reply(201, b"ok\n")
        return self.reply(200, files[path]) if path in files else self.reply(404, b"no such file\n")

    do_POST = do_GET


def cable(fd, url):
    text = b""
    while True:
        try:
            text += os.read(fd, 256)
        except OSError:
            return
        while b"\n" in text:
            line, text = text.split(b"\n", 1)
            m = re.fullmatch(rb"@mos (\d+) transfer (on|off|status)", line)
            if not m:
                continue
            state["seen"] += 1
            if state["seen"] == 1:  # a log line cuts the first answer
                os.write(fd, b"\n@mos " + m[1] + b" ok tranI (99) wifi: hello\r\n")
                continue
            if m[2] != b"status":
                state["on"] = m[2] == b"on"
            address = url if state["wifi"] else "none"
            answer = f"ok transfer=on url={address} code=4821 end" if state["on"] else "ok transfer=off end"
            os.write(fd, b"I (1) log: before\r\n\r\n@mos " + m[1] + b" " + answer.encode() + b"\r\nI (2) log: after\r\n")


web = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Web)
threading.Thread(target=web.serve_forever, daemon=True).start()
fd, slave = pty.openpty()
tty.setraw(slave)
threading.Thread(target=cable, args=(fd, f"http://127.0.0.1:{web.server_port}"), daemon=True).start()


def run(*args, fails=None):
    r = subprocess.run([sys.executable, str(TOOL), "--port", os.ttyname(slave), *map(str, args)],
                       capture_output=True, text=True, timeout=60)
    assert (r.returncode != 0) == bool(fails), (args, r)
    assert not fails or fails in r.stderr, (args, r)
    return r.stdout


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    assert run("status") == "transfer=off\n"  # asked again after the cut answer
    assert "code=4821" in run("transfer", "on") and state["on"]
    assert "Old.bin" in run("ls", "/firmwares") and state["on"]  # was on, stays on
    assert run("transfer", "off") == "transfer=off\n" and not state["on"]
    assert "Old.bin" in run("ls", "firmwares")
    run("ls", "C:/Git/firmwares", fails="leave out the first /")
    new = tmp / "my book.epub"
    new.write_bytes(os.urandom(300_000))
    run("put", new, "/firmwares")
    assert files["/firmwares/my book.epub"] == new.read_bytes() and not state["on"]  # was off, is off again
    clash = tmp / "old.bin"
    clash.write_bytes(b"new")
    run("put", clash, "/firmwares", fails="already there")
    assert "/firmwares/old.bin" not in files
    run("put", clash, "/firmwares", "--replace")
    run("get", "/firmwares/my book.epub", tmp / "back")
    assert (tmp / "back").read_bytes() == new.read_bytes()
    run("get", "/firmwares/my book.epub", tmp / "back", fails="already exists")
    run("get", "/none", tmp / "none", fails="no such file")
    assert not (tmp / "none").exists()
    state["damage"] = True
    run("put", clash, "/firmwares", "--replace", fails="damaged")
    state["wifi"] = False
    run("ls", fails="not connected to Wi-Fi")
    assert not state["on"]
print("device.py: ok")
