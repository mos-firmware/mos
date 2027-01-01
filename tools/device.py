#!/usr/bin/env python3
"""Turn file transfer on and off and copy files, with the device on a USB cable.

    python tools/device.py --port COM9 status
    python tools/device.py --port COM9 transfer on          # or: off
    python tools/device.py --port COM9 ls firmwares
    python tools/device.py --port COM9 put book.epub books
    python tools/device.py --port COM9 get notes/a.txt a.txt

ls, put and get turn transfer on if it is off, and then off again. put never
replaces a file unless you pass --replace, and reads the file back to check it.
There is no delete. Folders start at the top of the card. Set MOS_PORT to leave out --port.

The command goes over the cable; the files go over Wi-Fi, so this computer and
the device must be on the same network. Needs only Python 3.9 or later.
"""
import argparse
import hashlib
import json
import os
import random
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path, PurePosixPath

CHUNK = 64 * 1024


class DeviceError(Exception):
    pass


class WindowsPort:
    """A COM port with DTR and RTS low: changing them restarts the device."""

    def __init__(self, name):
        import ctypes
        from ctypes import wintypes as w

        class DCB(ctypes.Structure):
            _fields_ = [("DCBlength", w.DWORD), ("BaudRate", w.DWORD), ("flags", w.DWORD),
                        ("wReserved", w.WORD), ("XonLim", w.WORD), ("XoffLim", w.WORD),
                        ("ByteSize", ctypes.c_ubyte), ("Parity", ctypes.c_ubyte), ("StopBits", ctypes.c_ubyte),
                        ("XonChar", ctypes.c_char), ("XoffChar", ctypes.c_char), ("ErrorChar", ctypes.c_char),
                        ("EofChar", ctypes.c_char), ("EvtChar", ctypes.c_char), ("wReserved1", w.WORD)]

        self.ct, self.w = ctypes, w
        k = self.k = ctypes.WinDLL("kernel32", use_last_error=True)
        k.CreateFileW.restype = w.HANDLE
        k.CreateFileW.argtypes = [w.LPCWSTR, w.DWORD, w.DWORD, w.LPVOID, w.DWORD, w.DWORD, w.HANDLE]
        for f in (k.ReadFile, k.WriteFile):
            f.argtypes = [w.HANDLE, w.LPVOID, w.DWORD, ctypes.POINTER(w.DWORD), w.LPVOID]
        for f in (k.GetCommState, k.SetCommState, k.SetCommTimeouts):
            f.argtypes = [w.HANDLE, w.LPVOID]
        k.CloseHandle.argtypes = [w.HANDLE]
        self.h = k.CreateFileW("\\\\.\\" + name, 0xC0000000, 0, None, 3, 0, None)
        if self.h == w.HANDLE(-1).value:
            code = ctypes.get_last_error()
            self.h = None
            raise DeviceError({2: f"{name} not found: is the device plugged in and awake?",
                               5: f"{name} is in use by another program"}.get(code, f"cannot open {name} ({code})"))
        dcb = DCB(DCBlength=ctypes.sizeof(DCB))
        k.GetCommState(self.h, ctypes.byref(dcb))
        dcb.BaudRate, dcb.ByteSize, dcb.Parity, dcb.StopBits = 115200, 8, 0, 0
        dcb.flags = 1  # binary; no flow control, DTR and RTS low
        timeouts = (w.DWORD * 5)(20, 0, 200, 0, 2000)
        if not (k.SetCommState(self.h, ctypes.byref(dcb)) and k.SetCommTimeouts(self.h, timeouts)):
            self.close()
            raise DeviceError(f"cannot set up {name}")

    def _io(self, call, buf, n):
        done = self.w.DWORD()
        if not call(self.h, buf, n, self.ct.byref(done), None):
            raise DeviceError("the USB connection was lost")
        return done.value

    def read(self):
        buf = self.ct.create_string_buffer(4096)
        n = self._io(self.k.ReadFile, buf, 4096)
        return buf.raw[:n]

    def write(self, data):
        if self._io(self.k.WriteFile, self.ct.create_string_buffer(data, len(data)), len(data)) != len(data):
            raise DeviceError("the device does not read from the cable: is mOS running?")

    def close(self):
        if self.h is not None:
            self.k.CloseHandle(self.h)
            self.h = None


class PosixPort:
    def __init__(self, name):
        import select
        import termios
        self.select = select.select
        try:
            self.fd = os.open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError as e:
            raise DeviceError(f"cannot open {name}: {e.strerror}") from e
        mode = termios.tcgetattr(self.fd)
        mode[0] = mode[1] = mode[3] = 0
        # Without HUPCL the control lines stay put on close: no restart.
        mode[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        mode[4] = mode[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, mode)

    def read(self):
        if not self.select([self.fd], [], [], 0.2)[0]:
            return b""
        try:
            return os.read(self.fd, 4096)
        except OSError as e:
            raise DeviceError("the USB connection was lost") from e

    def write(self, data):
        while data:
            if not self.select([], [self.fd], [], 2)[1]:
                raise DeviceError("the device does not read from the cable: is mOS running?")
            data = data[os.write(self.fd, data):]

    def close(self):
        os.close(self.fd)


def card_path(text):
    """A path on the card, with or without the first slash."""
    if ":" in text or "\\" in text:
        raise DeviceError(f"{text} is not a path on the card. Git Bash on Windows changes paths that start with /: "
                          "leave out the first /")
    return "/" + text.strip("/")


def find_answer(text, number):
    """The whole answer to command `number` in console text, as a dict, or None."""
    m = re.search(rf"^@mos {number} (ok|error) ([^\r\n]*) end\r?\n", text, re.M)
    if not m:
        return None
    if m[1] == "error":
        raise DeviceError("the device answered: " + m[2].strip())
    return dict(part.split("=", 1) for part in m[2].split() if "=" in part)


class Device:
    def __init__(self, port):
        self.port = port
        self.url = self.code = None

    def command(self, text):
        """Send one command; try again, because a log line can cut an answer."""
        port = (WindowsPort if os.name == "nt" else PosixPort)(self.port)
        try:
            for _ in range(3):
                number = random.randrange(1, 10**6)
                port.write(f"\n@mos {number} {text}\n".encode())
                got, end = "", time.monotonic() + 4
                while time.monotonic() < end:
                    got += port.read().decode("utf-8", "replace")
                    answer = find_answer(got, number)
                    if answer is not None:
                        return answer
        finally:
            port.close()
        raise DeviceError("no answer: is mOS running, and new enough to have cable commands?")

    def on(self):
        """Turn transfer on and wait for an address. True if it was off before."""
        was_off = self.command("transfer status").get("transfer") != "on"
        answer = self.command("transfer on")
        end = time.monotonic() + 20
        while answer.get("url", "none") == "none" and time.monotonic() < end:
            time.sleep(1)
            answer = self.command("transfer status")
        if answer.get("url", "none") == "none":
            if was_off:
                self.command("transfer off")
            raise DeviceError("the device is not connected to Wi-Fi")
        self.url, self.code = answer["url"], answer["code"]
        return was_off

    def request(self, what, data=None, size=None, **query):
        url = f"{self.url}/api/{what}?" + urllib.parse.urlencode({"k": self.code, **query},
                                                                quote_via=urllib.parse.quote)
        req = urllib.request.Request(url, data=data, method="GET" if data is None else "POST")
        if size is not None:
            req.add_header("Content-Length", str(size))
            req.add_header("Content-Type", "application/octet-stream")
        try:
            return urllib.request.build_opener(urllib.request.ProxyHandler({})).open(req, timeout=30)
        except urllib.error.HTTPError as e:
            raise DeviceError(f"{what} {query.get('path', '')}: {e.read(200).decode('utf-8', 'replace').strip()}") from e
        except OSError as e:
            raise DeviceError(f"cannot reach {self.url}: is this computer on the same Wi-Fi?") from e

    def list(self, folder):
        with self.request("list", path=folder) as r:
            return json.load(r)

    def put(self, source, folder, replace):
        target = str(PurePosixPath(folder) / source.name)
        listing = self.list(folder)
        # The card ignores upper and lower case in names.
        found = any(e["n"].lower() == source.name.lower() for e in listing["entries"])
        if (found or listing["trunc"]) and not replace:
            raise DeviceError(f"{target} " + ("is already there" if found else "may be there (long folder)") +
                              "; pass --replace to replace it")
        size = source.stat().st_size
        with source.open("rb") as f:
            want = hashlib.file_digest(f, "sha256") if hasattr(hashlib, "file_digest") else hashlib.sha256(f.read())
            f.seek(0)
            self.request("put", data=f, size=size, path=target).close()
        got = hashlib.sha256()
        with self.request("get", path=target) as r:
            while chunk := r.read(CHUNK):
                got.update(chunk)
        if got.digest() != want.digest():
            raise DeviceError(f"{target} is damaged on the card: copy it again with --replace")
        print(f"copied {target} ({size:,} bytes, checked)")

    def get(self, path, target):
        if target.is_dir():
            target = target / PurePosixPath(path).name
        if target.exists():
            raise DeviceError(f"{target} already exists on this computer")
        part = target.with_name(target.name + ".part")
        with self.request("get", path=path) as r, part.open("wb") as f:
            while chunk := r.read(CHUNK):
                f.write(chunk)
        part.rename(target)
        print(f"saved {target} ({target.stat().st_size:,} bytes)")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", default=os.environ.get("MOS_PORT"), help="such as COM9 or /dev/ttyACM0")
    sub = p.add_subparsers(dest="do", required=True)
    sub.add_parser("status", help="is transfer on, and at which address")
    sub.add_parser("transfer", help="turn transfer on or off").add_argument("state", choices=["on", "off"])
    sub.add_parser("ls", help="list a folder on the card").add_argument("folder", nargs="?", default="/")
    c = sub.add_parser("put", help="copy files to a folder on the card")
    c.add_argument("files", nargs="+", type=Path)
    c.add_argument("folder", help="such as firmwares; it must exist")
    c.add_argument("--replace", action="store_true", help="replace files with the same name")
    c = sub.add_parser("get", help="copy one file from the card")
    c.add_argument("path")
    c.add_argument("target", nargs="?", type=Path, default=Path("."))
    a = p.parse_args()
    if not a.port:
        p.error("pass --port or set MOS_PORT")
    d = Device(a.port)
    if a.do in ("status", "transfer"):
        if a.do == "transfer" and a.state == "on":
            d.on()
        answer = d.command("transfer status" if a.do == "status" or a.state == "on" else "transfer off")
        print(" ".join(f"{k}={v}" for k, v in answer.items()))
        return
    if a.do == "put" and (missing := [str(f) for f in a.files if not f.is_file()]):
        raise DeviceError("not a file: " + ", ".join(missing))
    for name in ("folder", "path"):
        if hasattr(a, name):
            setattr(a, name, card_path(getattr(a, name)))
    was_off = d.on()
    try:
        if a.do == "ls":
            listing = d.list(a.folder)
            for e in listing["entries"]:
                print(f"{'folder' if e['d'] else format(e['s'], ','):>14}  {e['n']}")
            print(f"{listing['free']:,} bytes free" + (" (more files than shown)" if listing["trunc"] else ""))
        elif a.do == "put":
            for f in a.files:
                d.put(f, a.folder, a.replace)
        else:
            d.get(a.path, a.target)
    finally:
        if was_off:
            d.command("transfer off")


if __name__ == "__main__":
    try:
        main()
    except DeviceError as e:
        sys.exit(f"error: {e}")
