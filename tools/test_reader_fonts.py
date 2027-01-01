"""Read-only tests of the updater protocol and mReader's SD font fixture."""
import hashlib
import io
from pathlib import Path
import runpy
import struct
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[1]
READER = ROOT / "os/components/reader"
SERVER = runpy.run_path(str(ROOT / "tools/update-server.py"))


class FontTests(unittest.TestCase):
    def request(self, path, byte_range="", root=READER):
        # Exercise BaseHTTPRequestHandler without sockets, discovery or staging.
        output = io.BytesIO()

        class Handler(SERVER["make_handler"](root)):
            def setup(self):
                self.rfile = io.BytesIO(
                    f"GET /mos/{path} HTTP/1.0\r\nRange: bytes={byte_range}\r\n\r\n".encode())
                self.wfile = output

            def finish(self):
                pass

            def log_message(self, *args):
                pass

        Handler(None, ("localhost", 0), None)
        headers, data = output.getvalue().split(b"\r\n\r\n", 1)
        return int(headers.split()[1]), data

    def test_download(self):
        code, data = self.request("fonts.txt")
        self.assertEqual(code, 200)
        self.assertLess(len(data), 192)
        header, license_row, font_row = data.decode().splitlines()
        self.assertEqual(header, "mos-fonts 1")
        for name, row in (("OFL.txt", license_row), ("noto.bin", font_row)):
            length, digest = row.split()
            size = int(length)
            result = bytearray()
            for start in range(0, size, 131072):
                last = min(start + 131072, size) - 1
                code, piece = self.request("fonts/" + name, f"{start}-{last}")
                self.assertEqual(code, 206)
                self.assertEqual(len(piece), last - start + 1)
                self.assertEqual(self.request("fonts/" + name, f"{start}-{last}")[1], piece)
                result.extend(piece)
            self.assertEqual(hashlib.sha256(result).hexdigest(), digest)
            self.assertEqual(result, (READER / "fonts" / name).read_bytes())

    def test_invalid(self):
        self.assertEqual(self.request("fonts.txt", root=READER / "include")[0], 404)
        self.assertEqual(self.request("fonts/../CMakeLists.txt", "0-1")[0], 404)
        for invalid in ("", "0-131072", "2-1", "300000-400000"):
            self.assertEqual(self.request("fonts/noto.bin", invalid)[0], 416)

    def test_vector_catalog(self):
        import json
        import re
        from unittest.mock import patch
        catalog = json.loads((ROOT / "tools/reader-fonts.json").read_text())
        picker = (READER.parent / "shell/reader_catalog.inc").read_text()
        files = re.findall(r'"([A-Za-z0-9]+\.(?:ttf|otf))"', picker)
        self.assertEqual(len(files), 67)
        self.assertEqual(set(files), {name + spec["url"][-4:] for name, spec in catalog.items()})
        self.assertEqual(self.request("vector/../Font.ttf", "0-1")[0], 404)
        data = bytes(range(256))
        with patch("builtins.open", side_effect=lambda *a: io.BytesIO(data)):
            self.assertEqual(self.request("vector/Literata.ttf.txt"),
                             (200, f"256 {hashlib.sha256(data).hexdigest()}".encode()))
        self.assertEqual(self.request("vector/Unknown.ttf", "0-10")[0], 404)

    def test_strikes(self):
        data = (READER / "fonts/noto.bin").read_bytes()
        count, = struct.unpack_from("<I", data)
        expected = {(f, s) for f in (0, 1) for s in (18, 25, 28, 30, 36, 40, 44, 48, 56, 64)}
        for i in range(count):
            face, size, off, length, raw_size = struct.unpack_from("<HHIII", data, 4 + i*16)
            expected.remove((face, size))
            start = 4 + count*16 + off
            self.assertLessEqual(start + length, len(data))
            self.assertLessEqual(length, 544*1024)
            self.assertLessEqual(raw_size, 512*1024)
            raw = zlib.decompress(data[start:start+length])
            self.assertEqual(len(raw), raw_size)
            n, line, base = struct.unpack_from("<HBB", raw)
            self.assertTrue(n and base < line <= 128)
            prev = -1
            for j in range(n):
                cp, adv, w, h, _, y, offset = struct.unpack_from("<HBBBbbxI", raw, 4 + 12*j)
                self.assertTrue(prev < cp and max(adv, w) <= 128)
                self.assertTrue(-base <= y and y+h <= line-base)
                self.assertLessEqual(offset + (w*h+3)//4, len(raw)-4-12*n)
                prev = cp
        self.assertFalse(expected)


if __name__ == "__main__":
    unittest.main()
