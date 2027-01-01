#!/usr/bin/env python3
"""mos package tool: create, pack, inspect and validate `.mospkg` files.

  mospkg.py new <id> [-d DIR]        new app skeleton (manifest, app.c, icon)
  mospkg.py pack <dir> [-o FILE]     build a .mospkg (zip: manifest + ELF + assets)
  mospkg.py inspect <file>           print the manifest, ELF and icon summary
  mospkg.py install-check <file>     validate the way the device will install it
  mospkg.py icon <png>               check an icon and its 80x80 conversion
  mospkg.py icons <apps-root>        add icon.mosic to already-installed app dirs

A manifest (manifest.json in the app dir) is validated for id, name, version,
abiVersion, entry, permissions and minimum firmware. Permissions are `net`,
`shared-storage`, `audio`, `power`, `notify`, `vibrate`, `tasks`, `secrets`,
`user-read` and `user-write` (the shared user area under metalio/e-ink/user;
`user-write` implies read), `sd-read` (read-only whole-card access through
the `sd/` path prefix), and `microphone` (foreground 16 kHz WAV capture through
the audio service; separate from `audio`). `pack` fills size/sha256
of the ELF. `install-check` re-verifies a package without unpacking it: paths,
manifest, hashes, icon, and the ELF (RISC-V, ELF32, entry inside executable
code, every undefined symbol resolvable by the runtime).

Exit codes: 0 ok, 1 validation failed, 2 usage.
"""
import argparse
import hashlib
import json
import os
import re
import struct
import sys
import zipfile
import zlib

# Chinese manifests on a Windows console: never crash on encoding.
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass

ID_RE = re.compile(r"^[a-z][a-z0-9_-]{2,47}$")
SEMVER_RE = re.compile(r"^(0|[1-9]\d{0,5})\.(0|[1-9]\d{0,5})\.(0|[1-9]\d{0,5})$")
PERMISSIONS = {"net", "shared-storage", "audio", "power", "notify", "vibrate", "tasks",
               "secrets", "user-read", "user-write", "sd-read", "microphone"}
INTENT_ACTIONS = {"open-daily-note", "open-path", "open-book", "attach-voice-note",
                  "lookup-word", "create-flashcard-draft", "open-file", "dial",
                  "open-sms-thread", "edit-note", "edit-daily-note"}
ICON_SIZES = {90, 128}
ABI_VERSION = 2
MAX_PACKAGE_BYTES = 16 * 1024 * 1024
MAX_ENTRY_BYTES = 8 * 1024 * 1024

ELF_MACHINE_RISCV = 243
PT_LOAD = 1
PF_X = 1
SHT_DYNSYM = 11
SHN_UNDEF = 0


# --------------------------------------------------------------------- helpers
class Check:
    """Collects OK/FAIL lines so one run reports every problem, not the first."""

    def __init__(self, title):
        self.title = title
        self.errors = []

    def ok(self, message):
        print(f"  ok    {message}")

    def fail(self, message):
        print(f"  FAIL  {message}")
        self.errors.append(message)

    def warn(self, message):
        print(f"  warn  {message}")

    def finish(self):
        print()
        if self.errors:
            print(f"{self.title}: {len(self.errors)} problem(s)")
            return 1
        print(f"{self.title}: ok")
        return 0


def fail(message):
    print(f"mospkg: {message}", file=sys.stderr)
    raise SystemExit(1)


# -------------------------------------------------------------------- manifest
def validate_manifest(manifest, where="manifest.json", check=None):
    def bad(message):
        if check is not None:
            check.fail(f"{where}: {message}")
        else:
            fail(f"{where}: {message}")
        return False

    ok = True
    app_id = manifest.get("id", "")
    if not ID_RE.match(app_id):
        ok = bad(f"invalid id '{app_id}' (lowercase letter, then a-z0-9_- , 3-48 chars)") and ok
    else:
        if check is not None:
            check.ok(f"id = {app_id}")
    for key in ("name", "nameEn", "version", "entry"):
        if not manifest.get(key):
            ok = bad(f"{key} is required") and ok
    # mos_manifest_t uses 96-byte buffers, including the terminating NUL.
    for key in ("description", "descriptionEn"):
        if key in manifest:
            value = manifest[key]
            if not isinstance(value, str) or len(value.encode("utf-8")) >= 96:
                ok = bad(f"{key} must be a string of at most 95 UTF-8 bytes") and ok
    if manifest.get("version") and not SEMVER_RE.match(manifest["version"]):
        ok = bad("version must be major.minor.patch") and ok
    if manifest.get("abiVersion") != ABI_VERSION:
        ok = bad(f"abiVersion must be {ABI_VERSION} for the Mos runtime") and ok
    for permission in manifest.get("permissions", []):
        if permission not in PERMISSIONS:
            ok = bad(f"unknown permission '{permission}'") and ok
    if "intents" in manifest:
        handlers = manifest["intents"]
        if not isinstance(handlers, list):
            ok = bad("intents must be an array") and ok
        else:
            seen = set()
            for action in handlers:
                if not isinstance(action, str) or action not in INTENT_ACTIONS:
                    ok = bad("unknown intent action") and ok
                elif action in seen:
                    ok = bad(f"duplicate intent action '{action}'") and ok
                else:
                    seen.add(action)
    entry = manifest.get("entry", "")
    if entry:
        if os.path.isabs(entry) or ".." in entry.replace("\\", "/").split("/"):
            ok = bad("entry must be a relative path inside the package") and ok
        if entry.endswith("/"):
            ok = bad("entry must name a file") and ok
    min_fw = manifest.get("minFirmware")
    if min_fw is not None and not SEMVER_RE.match(str(min_fw)):
        ok = bad("minFirmware must be major.minor.patch") and ok
    return ok


def read_manifest_dir(app_dir, check=None):
    path = os.path.join(app_dir, "manifest.json")
    if not os.path.isfile(path):
        if check is not None:
            check.fail(f"missing {path}")
            return None
        fail(f"missing {path}")
    try:
        with open(path, encoding="utf-8") as handle:
            return json.load(handle)
    except json.JSONDecodeError as exc:
        if check is not None:
            check.fail(f"{path}: {exc}")
            return None
        fail(f"{path}: {exc}")


# ------------------------------------------------------------------------ icon
def png_info(data, where):
    """Returns (width, height, bit_depth, colour_type) or raises ValueError."""
    if len(data) < 33 or data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{where}: not a PNG file")
    if data[12:16] != b"IHDR":
        raise ValueError(f"{where}: missing IHDR")
    width, height, depth, ctype, comp, filt, interlace = struct.unpack(">IIBBBBB", data[16:29])
    if width == 0 or height == 0:
        raise ValueError(f"{where}: zero-sized image")
    if comp != 0 or filt != 0 or interlace not in (0, 1):
        raise ValueError(f"{where}: unsupported PNG compression/filter/interlace")
    return width, height, depth, ctype


def validate_icon(data, where="icon.png", check=None, required=False):
    def bad(message):
        if check is not None:
            check.fail(message)
            return False
        fail(message)

    def note(message):
        if check is not None:
            check.ok(message)

    if not data:
        if required:
            return bad(f"{where}: missing")
        if check is not None:
            check.warn(f"{where}: missing (the store expects one)")
        return True
    try:
        width, height, depth, ctype = png_info(data, where)
    except ValueError as exc:
        return bad(str(exc))

    if ctype not in (0, 2, 3, 4, 6):
        return bad(f"{where}: colour type {ctype} is not supported "
                   f"(gray, palette, RGB or RGBA)")
    if depth not in (1, 2, 4, 8, 16):
        return bad(f"{where}: unsupported bit depth {depth}")
    if ctype == 3 and depth not in (1, 2, 4, 8):
        return bad(f"{where}: unsupported palette depth {depth}")
    if ctype in (2, 6) and depth not in (8, 16):
        return bad(f"{where}: RGB/RGBA icons must be 8 or 16 bits per channel")
    if ctype == 4 and depth not in (8, 16):
        return bad(f"{where}: gray+alpha icons must be 8 or 16 bits per channel")
    if width not in ICON_SIZES or height not in ICON_SIZES:
        return bad(f"{where}: {width}x{height}; device icons are 128x128 (preferred) or 90x90")
    if width != height:
        return bad(f"{where}: {width}x{height} is not square")

    kind = "1-bit" if depth == 1 else f"{depth}-bit"
    colours = {0: "gray", 2: "rgb", 3: "palette", 4: "gray+alpha", 6: "rgba"}[ctype]
    note(f"{where}: {width}x{height} {kind} ({colours})")
    return True


# ------------------------------------------------------------------------- elf
def elf_info(data, where, check=None):
    """Parses the ELF32 little-endian header, program headers and dynsym."""
    def bad(message):
        if check is not None:
            check.fail(f"{where}: {message}")
            return None
        fail(f"{where}: {message}")

    if len(data) < 52 or data[:4] != b"\x7fELF":
        return bad("not an ELF file")
    if data[4] != 1:
        return bad(f"not ELF32 (class {data[4]}: 2 means a 64-bit host binary; "
                   "build with sdk/build_app.sh for esp32s31)")
    if data[5] != 1:
        return bad("not little-endian")
    e_type, e_machine = struct.unpack("<HH", data[16:20])
    e_entry = struct.unpack("<I", data[24:28])[0]
    e_phoff = struct.unpack("<I", data[28:32])[0]
    e_shoff = struct.unpack("<I", data[32:36])[0]
    e_phentsize, e_phnum = struct.unpack("<HH", data[42:46])
    e_shentsize, e_shnum = struct.unpack("<HH", data[46:50])

    info = {
        "type": "DYN" if e_type == 3 else f"type {e_type}",
        "machine": e_machine,
        "entry": e_entry,
        "entry_ok": False,
        "undefined": [],
    }

    if e_machine != ELF_MACHINE_RISCV:
        return bad(f"machine {e_machine}, expected {ELF_MACHINE_RISCV} (RISC-V)")

    # entry point must land inside an executable PT_LOAD segment
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        if off + 32 > len(data):
            return bad("truncated program headers")
        p_type, p_offset, p_vaddr, _p_paddr, p_filesz, p_memsz, p_flags, _align = struct.unpack(
            "<IIIIIIII", data[off:off + 32])
        if p_type == PT_LOAD and (p_flags & PF_X) and p_offset + p_filesz <= len(data):
            if p_vaddr <= e_entry < p_vaddr + p_memsz:
                info["entry_ok"] = True
                info["text"] = (p_vaddr, p_vaddr + p_memsz)
    if not info["entry_ok"]:
        return bad(f"entry 0x{e_entry:x} is not inside executable PT_LOAD code (mos_app_main missing?)")

    # undefined dynamic symbols
    if e_shoff and e_shnum:
        sections = []
        for i in range(e_shnum):
            off = e_shoff + i * e_shentsize
            if off + 40 > len(data):
                return bad("truncated section headers")
            sections.append(struct.unpack("<IIIIIIIIII", data[off:off + 40]))
        for sh in sections:
            sh_type, sh_offset, sh_size, sh_link, sh_entsize = sh[1], sh[4], sh[5], sh[6], sh[9]
            if sh_type != SHT_DYNSYM:
                continue
            if sh_link >= len(sections):
                continue
            str_off, str_size = sections[sh_link][4], sections[sh_link][5]
            strtab = data[str_off:str_off + str_size]
            entsize = sh_entsize or 16
            for pos in range(sh_offset, sh_offset + sh_size, entsize):
                if pos + 16 > len(data):
                    break
                st_name, _st_value, _st_size, _st_info, _st_other, st_shndx = struct.unpack(
                    "<IIIBBH", data[pos:pos + 16])
                if st_shndx != SHN_UNDEF or st_name == 0:
                    continue
                end = strtab.find(b"\0", st_name)
                name = strtab[st_name:end if end >= 0 else len(strtab)].decode("ascii", "replace")
                if name:
                    info["undefined"].append(name)
    info["undefined"] = sorted(set(info["undefined"]))
    return info


def runtime_exports(repo_root):
    """Reads [runtime-exports] from sdk/abi_symbols.txt."""
    path = os.path.join(repo_root, "sdk", "abi_symbols.txt")
    allowed = set()
    if not os.path.isfile(path):
        return allowed
    section = ""
    with open(path, encoding="utf-8") as handle:
        for line in handle:
            line = line.strip()
            if line.startswith("["):
                section = line.strip("[]").strip()
                continue
            if not line or line.startswith("#"):
                continue
            if section == "runtime-exports":
                allowed.add(line.split()[0])
    return allowed


# ------------------------------------------------------------- icon.mosic ---
# At pack time each icon.png becomes an icon.mosic the firmware can blit with
# no decoder: "MOSI", u16 width, u16 height, then 1-bit rows, MSB first,
# 0 = black ink, 1 = white paper (LVGL's I1 convention), stride (w+7)//8, no
# trailing padding. 80x80 matches the home tile (MOS_ICON_SZ).
MOSIC_MAGIC = b"MOSI"
MOSIC_TILE = 80
MOSIC_HEADER = 8
MOSIC_MAX_SIDE = 128
MOSIC_PALETTE = 2 * 4  # two lv_color32_t entries on the device

# Light 4x4 ordered dither (Bayer). A 1-bit source is unaffected; gray art keeps
# its line work instead of collapsing at one fixed threshold.
_BAYER4 = (
    (0, 8, 2, 10),
    (12, 4, 14, 6),
    (3, 11, 1, 9),
    (15, 7, 13, 5),
)


def _png_chunks(data, where):
    """Yields (kind, body) for every chunk, validating lengths."""
    pos = 8
    while pos + 8 <= len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        kind = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + length]
        if len(body) != length:
            raise ValueError(f"{where}: truncated {kind.decode('latin1', 'replace')} chunk")
        yield kind, body
        pos += 12 + length


def _paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def png_pixels(data, where="icon.png"):
    """Decode a non-interlaced PNG to (width, height, rows of luminance).

    Only zlib is used (no Pillow). Handles the PNGs the apps actually ship:
    1-bit grayscale, and — because an icon may be re-saved by an editor — gray
    at 2/4/8/16 bits, palette, RGB, gray+alpha and RGBA. Returns 0..255
    luminance per pixel (0 = black ink, 255 = white paper).
    """
    if len(data) < 33 or data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{where}: not a PNG file")
    width = height = depth = ctype = interlace = None
    palette = b""
    idat = bytearray()
    for kind, body in _png_chunks(data, where):
        if kind == b"IHDR":
            if len(body) != 13:
                raise ValueError(f"{where}: broken IHDR")
            width, height, depth, ctype, _comp, _filt, interlace = struct.unpack(">IIBBBBB", body)
        elif kind == b"PLTE":
            palette = bytes(body)
        elif kind == b"IDAT":
            idat += body
        elif kind == b"IEND":
            break
    if width is None:
        raise ValueError(f"{where}: missing IHDR")
    if width == 0 or height == 0:
        raise ValueError(f"{where}: zero-sized image")
    if width > 1024 or height > 1024:
        raise ValueError(f"{where}: {width}x{height} is too large")
    if interlace:
        raise ValueError(f"{where}: interlaced PNGs are not supported (save without Adam7)")
    if ctype not in (0, 2, 3, 4, 6):
        raise ValueError(f"{where}: unsupported colour type {ctype}")
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    if depth not in (1, 2, 4, 8, 16):
        raise ValueError(f"{where}: unsupported bit depth {depth}")
    if ctype == 3 and not palette:
        raise ValueError(f"{where}: palette image without PLTE")
    try:
        raw = zlib.decompress(bytes(idat))
    except zlib.error as exc:
        raise ValueError(f"{where}: broken image data ({exc})") from exc

    bits_per_pixel = depth * channels
    stride = (width * bits_per_pixel + 7) // 8
    bpp = max(1, (bits_per_pixel + 7) // 8)
    if len(raw) < height * (stride + 1):
        raise ValueError(f"{where}: image data is truncated")
    max_sample = (1 << depth) - 1

    def channel(row, px, c=0):
        if depth == 8:
            return row[px * channels + c]
        if depth == 16:
            return row[(px * channels + c) * 2]
        bit = px * depth
        return (row[bit // 8] >> (8 - depth - (bit % 8))) & max_sample

    def lum(row, x):
        alpha = 255
        if ctype == 3:
            index = channel(row, x)
            base = index * 3
            if base + 2 >= len(palette):
                raise ValueError(f"{where}: palette index {index} is out of range")
            r, g, b = palette[base], palette[base + 1], palette[base + 2]
            value = (r * 54 + g * 183 + b * 19) >> 8
        elif ctype in (0, 4):
            v = channel(row, x)
            value = v if depth >= 8 else v * 255 // max_sample
            if ctype == 4:
                alpha = channel(row, x, 1)
        else:
            r, g, b = channel(row, x, 0), channel(row, x, 1), channel(row, x, 2)
            if depth < 8:
                r, g, b = r * 255 // max_sample, g * 255 // max_sample, b * 255 // max_sample
            value = (r * 54 + g * 183 + b * 19) >> 8
            if ctype == 6:
                alpha = channel(row, x, 3)
        if alpha < 255:
            # Transparent pixels are paper: composite onto white, not black.
            value = (value * alpha + 255 * (255 - alpha) + 127) // 255
        return value

    rows = []
    previous = bytearray(stride)
    pos = 0
    for _y in range(height):
        filter_type = raw[pos]
        pos += 1
        row = bytearray(raw[pos:pos + stride])
        pos += stride
        if filter_type == 0:
            pass
        elif filter_type == 1:
            for x in range(bpp, stride):
                row[x] = (row[x] + row[x - bpp]) & 0xFF
        elif filter_type == 2:
            for x in range(stride):
                row[x] = (row[x] + previous[x]) & 0xFF
        elif filter_type == 3:
            for x in range(stride):
                left = row[x - bpp] if x >= bpp else 0
                row[x] = (row[x] + ((left + previous[x]) >> 1)) & 0xFF
        elif filter_type == 4:
            for x in range(stride):
                a = row[x - bpp] if x >= bpp else 0
                b = previous[x]
                c = previous[x - bpp] if x >= bpp else 0
                row[x] = (row[x] + _paeth(a, b, c)) & 0xFF
        else:
            raise ValueError(f"{where}: unknown row filter {filter_type}")
        rows.append(bytes(lum(row, x) for x in range(width)))
        previous = row
    return width, height, rows


def png_to_mosic(data, where="icon.png", size=MOSIC_TILE):
    """Convert PNG bytes to the on-device icon.mosic format."""
    width, height, rows = png_pixels(data, where)
    stride = (size + 7) // 8
    out = bytearray(MOSIC_HEADER + stride * size)
    out[0:4] = MOSIC_MAGIC
    struct.pack_into("<HH", out, 4, size, size)
    for ty in range(size):
        sy = ty * height // size
        row = rows[sy]
        base = MOSIC_HEADER + ty * stride
        for tx in range(size):
            sx = tx * width // size
            # 8..248: pure paper (255) stays white and pure ink (0) stays black,
            # while a gray source gets a light 16-level ordered dither.
            threshold = _BAYER4[ty & 3][tx & 3] * 16 + 8
            if row[sx] >= threshold:  # paper
                out[base + (tx >> 3)] |= 0x80 >> (tx & 7)
    return bytes(out)


def mosic_info(data, where):
    """Returns (width, height, stride, row_bytes) or raises ValueError."""
    if len(data) < MOSIC_HEADER or data[:4] != MOSIC_MAGIC:
        raise ValueError(f"{where}: not an icon.mosic file (magic MOSI)")
    width, height = struct.unpack("<HH", data[4:8])
    if width == 0 or height == 0 or width > MOSIC_MAX_SIDE or height > MOSIC_MAX_SIDE:
        raise ValueError(f"{where}: bad size {width}x{height}")
    row_bytes = (width + 7) // 8
    expected = MOSIC_HEADER + row_bytes * height
    if len(data) != expected:
        raise ValueError(f"{where}: {len(data)} B, expected {expected} B for {width}x{height}")
    return width, height, row_bytes, row_bytes * height


def validate_mosic(data, where="icon.mosic", check=None):
    try:
        width, height, row_bytes, _ = mosic_info(data, where)
    except ValueError as exc:
        if check is not None:
            check.fail(str(exc))
            return False
        fail(str(exc))
    if check is not None:
        check.ok(f"{where}: {width}x{height} 1-bit, {row_bytes} B/row, {len(data)} B")
    return True


def write_mosic(app_dir, reporter, name="icon.png"):
    """Convert APP_DIR/icon.png to icon.mosic. Returns the bytes or None."""
    path = os.path.join(app_dir, name)
    try:
        data = open(path, "rb").read()
    except OSError:
        return None
    try:
        return png_to_mosic(data, name)
    except ValueError as exc:
        reporter.warn(f"{exc}; icon.mosic omitted (the home tile keeps its glyph)")
        return None


def repo_root_of(path=None):
    here = os.path.dirname(os.path.abspath(path or __file__))
    return os.path.dirname(os.path.dirname(here)) if path is None else here


def symbol_allowed(symbol, allowed):
    return symbol.startswith("mos_") or symbol in allowed


# ------------------------------------------------------------------------- pack
def find_entry(app_dir, entry):
    """build_app.sh writes DIR/build/<entry>; a prebuilt DIR/<entry> also works."""
    built = os.path.join(app_dir, "build", entry)
    if os.path.isfile(built):
        return built
    direct = os.path.join(app_dir, entry)
    if os.path.isfile(direct):
        return direct
    return None


def pack(app_dir, output, check=None):
    manifest = read_manifest_dir(app_dir, check)
    if manifest is None:
        return 1
    reporter = check or Check("pack")
    if not validate_manifest(manifest, "manifest.json", reporter):
        return reporter.finish()

    entry = manifest["entry"]
    elf_path = find_entry(app_dir, entry)
    if elf_path is None:
        reporter.fail(f"missing entry binary {entry} (looked in the app dir and build/)")
        return reporter.finish()
    data = open(elf_path, "rb").read()
    if len(data) > MAX_ENTRY_BYTES:
        reporter.fail(f"{entry} is {len(data)} bytes; the runtime limit is {MAX_ENTRY_BYTES}")
        return reporter.finish()

    info = elf_info(data, entry, reporter)
    if info is None:
        return reporter.finish()
    reporter.ok(f"{entry}: {len(data)} B, RISC-V ELF32, entry 0x{info['entry']:x}")
    allowed = runtime_exports(repo_root_of())
    bad = [s for s in info["undefined"] if not symbol_allowed(s, allowed)]
    if bad:
        reporter.fail(f"{entry}: unresolved symbols not exported by the runtime: {', '.join(bad)}")
        return reporter.finish()
    if info["undefined"]:
        reporter.ok(f"{entry}: imports {', '.join(info['undefined'])} (runtime)")

    icon_path = os.path.join(app_dir, "icon.png")
    icon = b""
    mosic = None
    if os.path.isfile(icon_path):
        icon = open(icon_path, "rb").read()
        # Decode first: an icon we cannot read only costs the tile its artwork
        # (it keeps the glyph), so pack warns instead of failing. Once it does
        # decode, the store's format/size rules are enforced as before.
        mosic = write_mosic(app_dir, reporter)
        if mosic is not None:
            validate_icon(icon, "icon.png", reporter)
            reporter.ok(f"icon.mosic: {MOSIC_TILE}x{MOSIC_TILE} 1-bit, {len(mosic)} B")
    else:
        reporter.warn("icon.png: missing (the store expects one)")

    manifest["size"] = len(data)
    manifest["sha256"] = hashlib.sha256(data).hexdigest()
    manifest.setdefault("permissions", [])
    manifest.setdefault("assets", "assets")

    output = output or os.path.join(app_dir, f"{manifest['id']}.mospkg")
    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED) as archive:
        archive.writestr("manifest.json", json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")
        archive.writestr(entry, data)
        if icon:
            archive.writestr("icon.png", icon)
        if mosic:
            # The installer keeps icon.png and everything under assets/, so the
            # copy it actually unpacks lives there. The root copy is what a
            # directly-installed app directory (and a future allow-list entry)
            # will carry; the shell checks root first, then assets/.
            archive.writestr("icon.mosic", mosic)
            archive.writestr("assets/icon.mosic", mosic)
        assets = os.path.join(app_dir, manifest["assets"])
        if os.path.isdir(assets):
            for root, _, files in os.walk(assets):
                for name in sorted(files):
                    full = os.path.join(root, name)
                    rel = os.path.relpath(full, app_dir).replace(os.sep, "/")
                    if rel == "assets/icon.mosic":
                        continue  # generated above
                    archive.write(full, rel)

    size = os.path.getsize(output)
    reporter.ok(f"{output}  {size} B  id={manifest['id']} v{manifest['version']}")
    return reporter.finish()


# ---------------------------------------------------------------------- inspect
def inspect(path, as_json=False):
    check = Check(f"inspect {path}")
    try:
        archive = zipfile.ZipFile(path)
    except (OSError, zipfile.BadZipFile) as exc:
        fail(f"{path}: {exc}")
    with archive:
        names = archive.namelist()
        if as_json:
            print(json.dumps({"entries": names}, indent=2))
            return 0
        try:
            manifest = json.loads(archive.read("manifest.json"))
        except (KeyError, json.JSONDecodeError) as exc:
            check.fail(f"manifest.json: {exc}")
            return check.finish()
        print(json.dumps(manifest, ensure_ascii=False, indent=2))
        validate_manifest(manifest, "manifest.json", check)
        entry = manifest.get("entry", "")
        if entry not in names:
            check.fail(f"entry {entry} is not in the package")
        else:
            data = archive.read(entry)
            info = elf_info(data, entry, check)
            if info:
                check.ok(f"{entry}: {len(data)} B, RISC-V, entry 0x{info['entry']:x}, "
                         f"imports {', '.join(info['undefined']) or 'none'}")
        if "icon.png" in names:
            validate_icon(archive.read("icon.png"), "icon.png", check)
        for name in ("icon.mosic", "assets/icon.mosic"):
            if name in names:
                validate_mosic(archive.read(name), name, check)
        return check.finish()


# ---------------------------------------------------------------- install-check
def install_check(path):
    check = Check(f"install-check {path}")
    size = os.path.getsize(path)
    if size > MAX_PACKAGE_BYTES:
        check.fail(f"package is {size} B, larger than {MAX_PACKAGE_BYTES}")
        return check.finish()

    try:
        archive = zipfile.ZipFile(path)
    except (OSError, zipfile.BadZipFile) as exc:
        check.fail(f"not a readable zip: {exc}")
        return check.finish()

    allowed = runtime_exports(repo_root_of())
    with archive:
        names = archive.namelist()
        if len(names) != len(set(names)):
            check.fail("duplicate entries in the zip")
        else:
            check.ok(f"{len(names)} entries, {size} B")

        bad_paths = [n for n in names
                     if n.startswith("/") or ".." in n.replace("\\", "/").split("/") or ":" in n]
        if bad_paths:
            check.fail(f"unsafe paths: {', '.join(bad_paths[:4])}")
        else:
            check.ok("all paths relative, no '..'")

        if "manifest.json" not in names:
            check.fail("manifest.json missing at the package root")
            return check.finish()
        try:
            manifest = json.loads(archive.read("manifest.json"))
        except json.JSONDecodeError as exc:
            check.fail(f"manifest.json: {exc}")
            return check.finish()
        if not validate_manifest(manifest, "manifest.json", check):
            pass

        entry = manifest.get("entry", "")
        if not entry or entry not in names:
            check.fail(f"entry {entry!r} is not in the package")
            return check.finish()

        data = archive.read(entry)
        if len(data) > MAX_ENTRY_BYTES:
            check.fail(f"{entry} is {len(data)} B, limit {MAX_ENTRY_BYTES}")
        digest = hashlib.sha256(data).hexdigest()
        if manifest.get("size") != len(data):
            check.fail(f"size mismatch: manifest {manifest.get('size')} != {len(data)}")
        else:
            check.ok(f"size {len(data)} B matches manifest")
        if manifest.get("sha256") != digest:
            check.fail("sha256 mismatch (package was modified after packing)")
        else:
            check.ok("sha256 matches manifest")

        info = elf_info(data, entry, check)
        if info is not None:
            check.ok(f"{entry}: RISC-V ELF32 {info['type']}, entry 0x{info['entry']:x} in code")
            bad = [s for s in info["undefined"] if not symbol_allowed(s, allowed)]
            if bad:
                check.fail(f"unresolved symbols: {', '.join(bad)}")
            else:
                check.ok(f"imports resolvable ({', '.join(info['undefined']) or 'none'})")

        if "icon.png" in names:
            validate_icon(archive.read("icon.png"), "icon.png", check, required=True)
        else:
            check.warn("icon.png missing (home screen will show a placeholder)")
        has_mosic = False
        for name in ("icon.mosic", "assets/icon.mosic"):
            if name in names:
                validate_mosic(archive.read(name), name, check)
                has_mosic = True
        if "icon.png" in names and not has_mosic:
            check.warn("icon.mosic missing: the home tile keeps its glyph "
                       "(repack with mospkg.py pack)")

        declared = manifest.get("assets", "assets")
        if declared != "assets":
            check.warn(f"assets folder is '{declared}' (the device reads 'assets/')")
        total = sum(entry_.file_size for entry_ in archive.infolist())
        check.ok(f"uncompressed payload {total} B")
    return check.finish()


# ----------------------------------------------------------------------- new app
def png_mono_icon(size):
    """A 1-bit placeholder icon: black squircle outline with a hollow square."""
    stride = (size + 7) // 8
    rows = []
    cx = size / 2.0
    for y in range(size):
        row = bytearray(stride)
        for x in range(size):
            inside = False
            # squircle-ish: rounded square with a 10% corner radius
            r = size * 0.22
            dx = abs(x + 0.5 - cx) - (size / 2.0 - r)
            dy = abs(y + 0.5 - cx) - (size / 2.0 - r)
            if dx <= 0 and dy <= 0:
                inside = True
            elif dx > 0 and dy > 0 and dx * dx + dy * dy <= r * r:
                inside = True
            if inside:
                inner = abs(x + 0.5 - cx) < size * 0.26 and abs(y + 0.5 - cx) < size * 0.26
                ring = abs(x + 0.5 - cx) > size * 0.34 or abs(y + 0.5 - cx) > size * 0.34
                ink = (not inner) and (not ring)
                if ink:
                    row[x // 8] |= 0x80 >> (x % 8)
        rows.append(bytes(row))
    return png_encode_gray1(size, size, rows)


def png_encode_gray1(width, height, rows):
    def chunk(kind, payload):
        return (struct.pack(">I", len(payload)) + kind + payload
                + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))

    raw = b"".join(b"\x00" + row for row in rows)
    ihdr = struct.pack(">IIBBBBB", width, height, 1, 0, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def logo_png_to_icon(data, where="logo.png", size=90, margin=4, threshold=128):
    """Turn a brand logo PNG into a 1-bit app tile icon.

    The logo's ink bounding box is cropped, scaled with box-area averaging
    (aspect preserved) to fit inside `size - 2 * margin`, and centred on white
    paper. Transparent pixels are composited onto white by png_pixels(), so
    RGBA marks (black ink on transparency) work without Pillow.
    """
    width, height, rows = png_pixels(data, where)
    xxs = []
    yys = []
    for y in range(height):
        row = rows[y]
        for x in range(width):
            if row[x] < threshold:
                xxs.append(x)
                yys.append(y)
    if not xxs:
        raise ValueError(f"{where}: logo has no ink")
    cx0, cx1 = min(xxs), max(xxs) + 1
    cy0, cy1 = min(yys), max(yys) + 1
    cw, ch = cx1 - cx0, cy1 - cy0
    box = size - 2 * margin
    scale = min(box / cw, box / ch)
    dw = max(1, int(round(cw * scale)))
    dh = max(1, int(round(ch * scale)))
    ox = (size - dw) // 2
    oy = (size - dh) // 2

    # Integral image of luminance for exact box averages.
    pw = width + 1
    prefix = [0] * (pw * (height + 1))
    for y in range(height):
        run = 0
        src_row = rows[y]
        cur = (y + 1) * pw
        prev = y * pw
        for x in range(width):
            run += src_row[x]
            prefix[cur + x + 1] = prefix[prev + x + 1] + run

    stride = (size + 7) // 8
    out_rows = [bytearray(b"\xff" * stride) for _ in range(size)]
    for ty in range(dh):
        sy0 = cy0 + (ty * ch) // dh
        sy1 = cy0 + ((ty + 1) * ch + dh - 1) // dh
        if sy1 <= sy0:
            sy1 = sy0 + 1
        row = out_rows[oy + ty]
        base_top = sy0 * pw
        base_bot = sy1 * pw
        for tx in range(dw):
            sx0 = cx0 + (tx * cw) // dw
            sx1 = cx0 + ((tx + 1) * cw + dw - 1) // dw
            if sx1 <= sx0:
                sx1 = sx0 + 1
            total = (prefix[base_bot + sx1] - prefix[base_top + sx1]
                     - prefix[base_bot + sx0] + prefix[base_top + sx0])
            area = (sx1 - sx0) * (sy1 - sy0)
            if total * 1.0 / area < threshold:  # ink
                px = ox + tx
                row[px >> 3] &= ~(0x80 >> (px & 7))
    return png_encode_gray1(size, size, [bytes(r) for r in out_rows])


APP_C_TEMPLATE = """\
/*
 * {name} — a Mos app.
 *
 * Build:  sdk/build_app.sh -a {app_path} -n {app_id}
 * Try it: sim/run.sh {app_id}
 * Pack:   python tools/mospkg/mospkg.py pack {app_path}
 */
#include "mos_api.h"

static const struct mos_api *api;
static void *root;

static void on_tap(void *widget, mos_event_t event, void *data, void *context) {{
    (void)widget;
    (void)data;
    (void)context;
    if (event == MOS_EVENT_CLICK) {{
        api->toast(api->host_context, "Hello from {name}");
    }}
}}

int mos_app_main(int argc, char **argv) {{
    if (argc != 1 || argv == NULL || argv[0] == NULL) {{
        return 1;
    }}
    api = (const struct mos_api *)argv[0];
    if (api->abi_version != MOS_ABI_VERSION || !MOS_HAS_FIELD(api, button) ||
        (api->caps & MOS_CAP_UI) == 0) {{
        return 2;
    }}

    void *host = api->host_context;
    root = api->root(host);

    mos_rect_t title = {{20, 20, api->width - 40, 30}};
    api->label(host, root, title, "{name}");

    mos_rect_t button = {{20, 70, api->width - 40, 56}};
    api->button(host, root, button, "Tap me", on_tap, NULL);
    return 0;
}}
"""

MANIFEST_TEMPLATE = """\
{{
  "id": "{app_id}",
  "name": "{name}",
  "nameEn": "{name_en}",
  "description": "{name}",
  "descriptionEn": "{name}",
  "version": "0.1.0",
  "abiVersion": 2,
  "entry": "{app_id}.elf",
  "permissions": [],
  "minFirmware": "0.1.0"
}}
"""

README_TEMPLATE = """\
# {name}

A Mos app (ABI 2).

```sh
sdk/build_app.sh -a {app_path} -n {app_id}   # build {app_id}.elf for esp32s31
sim/run.sh {app_id}                      # render a frame on the desktop
python tools/mospkg/mospkg.py pack {app_path}
python tools/mospkg/mospkg.py install-check {app_path}/{app_id}.mospkg
```

Icon: 128x128 (or 90x90) grayscale PNG, named `icon.png`. `pack` converts it to
an 80x80 1-bit `icon.mosic` (the home tile shows that; the PNG itself lets the
store and a PC show the app).
"""


def new_app(app_id, directory=None):
    if not ID_RE.match(app_id):
        fail(f"invalid id '{app_id}' (lowercase letter, then a-z0-9_- , 3-48 chars)")
    app_path = os.path.abspath(directory or app_id)
    if os.path.isdir(app_path) and os.listdir(app_path):
        fail(f"{app_path} already exists and is not empty")
    os.makedirs(app_path, exist_ok=True)
    name_en = " ".join(part.capitalize() for part in re.split(r"[-_]", app_id))
    with open(os.path.join(app_path, "app.c"), "w", encoding="utf-8", newline="\n") as handle:
        handle.write(APP_C_TEMPLATE.format(name=name_en, app_id=app_id, app_path=app_path))
    with open(os.path.join(app_path, "manifest.json"), "w", encoding="utf-8", newline="\n") as handle:
        handle.write(MANIFEST_TEMPLATE.format(app_id=app_id, name=name_en, name_en=name_en))
    with open(os.path.join(app_path, "README.md"), "w", encoding="utf-8", newline="\n") as handle:
        handle.write(README_TEMPLATE.format(name=name_en, app_id=app_id, app_path=app_path))
    icon = png_mono_icon(128)
    with open(os.path.join(app_path, "icon.png"), "wb") as handle:
        handle.write(icon)
    os.makedirs(os.path.join(app_path, "assets"), exist_ok=True)

    print(f"created {app_path}")
    print("  app.c  manifest.json  README.md  icon.png  assets/")
    print(f"  next: sdk/build_app.sh -a {app_path} -n {app_id}")
    return 0


# ----------------------------------------------------- already-installed apps
def convert_icons(root):
    """Add icon.mosic next to icon.png in each installed app directory.

    Apps installed before W36 came from packages without icon.mosic, so the
    home tile keeps its glyph. Run this over the apps folder (visible as
    /metalio/e-ink/apps on the card, or over USB disk mode) and reboot; the
    shell picks the file up without a package reinstall.
    """
    check = Check(f"icons {root}")
    if not os.path.isdir(root):
        check.fail(f"{root} is not a directory")
        return check.finish()
    converted = 0
    missing = 0
    for entry in sorted(os.listdir(root)):
        app_dir = os.path.join(root, entry)
        if not os.path.isdir(app_dir):
            continue
        if not os.path.isfile(os.path.join(app_dir, "icon.png")):
            missing += 1
            continue
        mosic = write_mosic(app_dir, check)
        if mosic is None:
            continue
        path = os.path.join(app_dir, "icon.mosic")
        with open(path, "wb") as handle:
            handle.write(mosic)
        check.ok(f"{entry}: icon.mosic {MOSIC_TILE}x{MOSIC_TILE}, {len(mosic)} B")
        converted += 1
    check.ok(f"{converted} app(s) converted" + (f", {missing} without icon.png" if missing else ""))
    return check.finish()


# ------------------------------------------------------------------------ main
def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    p_new = sub.add_parser("new", help="create an app skeleton")
    p_new.add_argument("app_id")
    p_new.add_argument("-d", "--directory", help="target directory (default: ./<id>)")

    p_pack = sub.add_parser("pack", help="build a .mospkg")
    p_pack.add_argument("app_dir")
    p_pack.add_argument("-o", "--output")

    p_inspect = sub.add_parser("inspect", help="print manifest, ELF and icon info")
    p_inspect.add_argument("package")
    p_inspect.add_argument("--json", action="store_true")

    p_check = sub.add_parser("install-check", help="validate a package like the device")
    p_check.add_argument("package")

    p_icon = sub.add_parser("icon", help="validate an icon PNG")
    p_icon.add_argument("png")

    p_icons = sub.add_parser("icons", help="add icon.mosic to installed app directories")
    p_icons.add_argument("apps_root")

    args = parser.parse_args()
    if args.command == "new":
        return new_app(args.app_id, args.directory)
    if args.command == "pack":
        return pack(os.path.abspath(args.app_dir), args.output)
    if args.command == "inspect":
        return inspect(args.package, args.json)
    if args.command == "install-check":
        return install_check(args.package)
    if args.command == "icon":
        data = open(args.png, "rb").read()
        check = Check(f"icon {args.png}")
        validate_icon(data, os.path.basename(args.png), check, required=True)
        mosic = write_mosic(os.path.dirname(os.path.abspath(args.png)) or ".", check,
                            os.path.basename(args.png))
        if mosic:
            check.ok(f"icon.mosic: {MOSIC_TILE}x{MOSIC_TILE} 1-bit, {len(mosic)} B")
        return check.finish()
    if args.command == "icons":
        return convert_icons(os.path.abspath(args.apps_root))
    return 2


if __name__ == "__main__":
    sys.exit(main())