"""Build a compressed, multi-section EPUB for the emulator diagnostic."""
import base64
import io
import sys
import zipfile
import struct
import zlib
from pathlib import Path

buf = io.BytesIO()
with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as book:
    book.writestr("mimetype", "application/epub+zip", zipfile.ZIP_STORED)
    book.writestr("META-INF/container.xml", """<container version="1.0"
        xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles>
        <rootfile full-path="OPS/content.opf" media-type="application/oebps-package+xml"/>
        </rootfiles></container>""")
    # A two-tone 2x2 grayscale PNG exercises EPUB discovery and L8 decoding.
    def chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data +
                struct.pack(">I", zlib.crc32(kind + data)))

    cover = (b"\x89PNG\r\n\x1a\n" +
             chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 0, 0, 0, 0)) +
             chunk(b"IDAT", zlib.compress(b"\0\0\xff\0\0\xff")) + chunk(b"IEND", b""))
    book.writestr("OPS/cover.png", cover)
    manifest = ['<item id="art" href="cover.png" media-type="image/png" properties="cover-image"/>']
    spine = []
    for i in range(99):
        manifest.append(f'<item id="s{i}" href="{i}.xhtml" media-type="application/xhtml+xml"/>')
        spine.append(f'<itemref idref="s{i}"/>')
        body = "".join(f"<p>Section {i}, paragraph {j}. é˜…è¯»æµ‹è¯•ã€‚ A page of text for mOS.</p>"
                       for j in range(1 if i == 0 else 80))
        book.writestr(f"OPS/{i}.xhtml",
                      f'<html xmlns="http://www.w3.org/1999/xhtml"><body>{body}</body></html>')
    book.writestr("OPS/content.opf", f"""<package version="2.0" xmlns="http://www.idpf.org/2007/opf"
        unique-identifier="id"><metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
        <dc:identifier id="id">mos99</dc:identifier><dc:title>mOS 99</dc:title>
        <dc:language>en</dc:language></metadata><manifest>{''.join(manifest)}</manifest>
        <spine>{''.join(spine)}</spine></package>""")

Path(sys.argv[1]).write_text(",".join(map(str, buf.getvalue())), encoding="ascii")

# Loose book, no OPF cover marker. The first XHTML page points to a JPEG.
# The 16x16 grayscale test pattern is black on the left and white on the right.
jpeg = base64.b64decode(
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgMCAgMDAwMEAwMEBQgFBQQEBQoHBwYIDAoMDAsK"
    "CwsNDhIQDQ4RDgsLEBYQERMUFRUVDA8XGBYUGBIUFRT/wAALCAAQABABAREA/8QAFQABAQAAAAAAAA"
    "AAAAAAAAAACgn/xAAUEAEAAAAAAAAAAAAAAAAAAAAA/9oACAEBAAA/AJVFUCrlUP/Z")
root = io.BytesIO()
with zipfile.ZipFile(buf) as src, zipfile.ZipFile(root, "w", compression=zipfile.ZIP_DEFLATED) as book:
    for name in ("mimetype", "META-INF/container.xml"):
        book.writestr(name, src.read(name))
    book.writestr("OPS/content.opf", """<package version="2.0" xmlns="http://www.idpf.org/2007/opf">
        <metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
        <dc:title>Root novel</dc:title><dc:creator>Test author</dc:creator></metadata>
        <manifest><item id="image" href="art.jpg" media-type="image/jpeg"/>
        <item id="first" href="text/front.xhtml" media-type="application/xhtml+xml"/></manifest>
        <spine><itemref idref="first"/></spine></package>""")
    book.writestr("OPS/text/front.xhtml", '<html><body><img src="../art.jpg"/></body></html>')
    book.writestr("OPS/art.jpg", jpeg)
Path(sys.argv[1]).with_name("reader_root_fixture.inc").write_text(
    ",".join(map(str, root.getvalue())), encoding="ascii")
