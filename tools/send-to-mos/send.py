#!/usr/bin/env python3
"""send-to-mos — turn a URL or a local file into a Mos "Read later" article.

    send.py https://example.com/article
    send.py saved-page.html --title "A better title"
    send.py --watch inbox            # convert URLs dropped into ./inbox

The output is a plain .txt file (title on line 1, optional source:/saved:
lines, then the text) that apps/readlater reads from its inbox folder. No API
keys, no accounts. Extraction tries trafilatura, then readability-lxml, then a
stdlib tag stripper, so it works with nothing installed.

Exit codes: 0 ok, 1 conversion failed, 2 usage.
"""
from __future__ import annotations

import argparse
import datetime as _dt
import html as _html
import math
import re
import shutil
import sys
import time
import unicodedata
from html.parser import HTMLParser
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.parse import urlparse
from urllib.request import Request, urlopen

VERSION = "0.1"
UA = f"Mozilla/5.0 (compatible; send-to-mos/{VERSION}; read-later)"
MAX_DOWNLOAD = 8 * 1024 * 1024
MAX_BODY = 300_000          # characters kept per article
DEFAULT_OUT = Path("inbox")
SD_INBOX = "metalio/e-ink/apps/readlater/data/inbox/"

BLOCK_TAGS = {
    "address", "article", "blockquote", "dd", "div", "dl", "dt", "figcaption",
    "figure", "h1", "h2", "h3", "h4", "h5", "h6", "hr", "li", "main", "ol",
    "p", "pre", "section", "table", "tr", "ul",
}
SKIP_TAGS = {
    "script", "style", "noscript", "svg", "iframe", "template", "form", "nav",
    "header", "footer", "aside", "button", "select", "textarea", "picture",
    "video", "audio", "canvas",
}


# --------------------------------------------------------------------- errors

class ConvertError(RuntimeError):
    pass


# ---------------------------------------------------------------- HTML text

class _TextExtractor(HTMLParser):
    """A small, forgiving HTML-to-text pass: block tags become paragraphs."""

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.parts: list[str] = []
        self.skip = 0

    def handle_starttag(self, tag, attrs):
        if tag in SKIP_TAGS:
            self.skip += 1
            return
        if tag == "br":
            self._break()
        elif tag in BLOCK_TAGS:
            self._break()

    def handle_startendtag(self, tag, attrs):
        if tag == "br":
            self._break()

    def handle_endtag(self, tag):
        if tag in SKIP_TAGS:
            if self.skip:
                self.skip -= 1
            return
        if tag in BLOCK_TAGS:
            self._break()

    def handle_data(self, data):
        if self.skip == 0 and data:
            self.parts.append(data)

    def _break(self):
        if self.parts and not self.parts[-1].endswith("\n"):
            self.parts.append("\n\n")


def clean_text(text: str) -> str:
    """Normalise whitespace, keep paragraph breaks, drop runs of blank lines."""
    if not text:
        return ""
    text = _html.unescape(text)
    text = text.replace("\r\n", "\n").replace("\r", "\n").replace("\u00a0", " ")
    text = text.replace("\u200b", "").replace("\ufeff", "")
    out: list[str] = []
    blank = 0
    for raw_line in text.split("\n"):
        line = re.sub(r"[ \t\f\v]+", " ", raw_line).strip()
        if not line:
            blank += 1
            if out and blank <= 1:
                out.append("")
            continue
        blank = 0
        out.append(line)
    while out and out[-1] == "":
        out.pop()
    return "\n".join(out).strip()


def html_to_text(markup: str) -> str:
    parser = _TextExtractor()
    try:
        parser.feed(markup)
        parser.close()
    except Exception:  # HTMLParser is forgiving, but never lose the page
        pass
    return clean_text("".join(parser.parts))


class _HeadParser(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.metas: dict[str, str] = {}
        self.title = ""
        self.h1 = ""
        self._in_title = False
        self._in_h1 = False

    def handle_starttag(self, tag, attrs):
        attrs = dict(attrs)
        if tag == "meta":
            key = (attrs.get("property") or attrs.get("name") or "").lower()
            content = attrs.get("content")
            if key and content and key not in self.metas:
                self.metas[key] = content
        elif tag == "title":
            self._in_title = True
        elif tag == "h1":
            self._in_h1 = True

    def handle_endtag(self, tag):
        if tag == "title":
            self._in_title = False
        elif tag == "h1":
            self._in_h1 = False

    def handle_data(self, data):
        if self._in_title:
            self.title += data
        elif self._in_h1:
            self.h1 += data


def _head(html_text: str) -> _HeadParser:
    head = _HeadParser()
    try:
        head.feed(html_text[:200_000])
        head.close()
    except Exception:
        pass
    return head


def extract_title(html_text: str, fallback: str = "") -> str:
    head = _head(html_text)
    for key in ("og:title", "twitter:title", "headline"):
        value = head.metas.get(key)
        if value:
            return clean_text(value).replace("\n", " ").strip()
    if head.title.strip():
        title = clean_text(head.title).replace("\n", " ").strip()
        # Trim a trailing " | Site" / " - Site" when the stem is still useful.
        for sep in (" | ", " — ", " – ", " - "):
            if sep in title:
                first = title.split(sep)[0].strip()
                if len(first) >= 12:
                    title = first
                    break
        return title
    if head.h1.strip():
        return clean_text(head.h1).replace("\n", " ").strip()
    return fallback


def _region_text(markup: str) -> str:
    """Prefer <article>/<main> when it is a meaningful share of the page."""
    best = html_to_text(markup)
    for tag in ("article", "main"):
        match = re.search(rf"<{tag}\b[^>]*>(.*?)</{tag}>", markup, re.I | re.S)
        if not match:
            continue
        candidate = html_to_text(match.group(1))
        if len(candidate) >= max(400, len(best) // 4) and len(candidate) > len(best) * 0.25:
            best = candidate
            break
    return best


def extract_html(markup: str, engine: str = "auto") -> str:
    """Readable text from HTML. Never raises: the fallback always returns text."""
    if engine in ("auto", "trafilatura"):
        try:
            import trafilatura  # type: ignore

            text = trafilatura.extract(
                markup, include_comments=False, include_tables=False,
                favor_recall=True, output_format="txt",
            )
            text = clean_text(text or "")
            if len(text) >= 120:
                return text
        except Exception:
            pass

    if engine in ("auto", "readability"):
        try:
            from readability import Document  # type: ignore

            summary = Document(markup).summary()
            text = clean_text(html_to_text(summary))
            if len(text) >= 120:
                return text
        except Exception:
            pass

    text = _region_text(markup)
    if not text:
        raise ConvertError("no readable text found in the HTML")
    return text


# ------------------------------------------------------------------- fetch

def _decode(raw: bytes, content_type: str | None) -> str:
    charset = None
    if content_type:
        match = re.search(r"charset=([\w.-]+)", content_type, re.I)
        if match:
            charset = match.group(1)
    if not charset:
        match = re.search(rb"<meta[^>]+charset=[\"']?([\w.-]+)", raw[:4096], re.I)
        if match:
            charset = match.group(1).decode("ascii", "ignore")
    for candidate in (charset, "utf-8"):
        if not candidate:
            continue
        try:
            return raw.decode(candidate)
        except (LookupError, UnicodeDecodeError):
            continue
    return raw.decode("utf-8", errors="replace")


def fetch(url: str, timeout: float = 30.0) -> tuple[str, str, str | None]:
    """Returns (text, final_url, content_type). Raises ConvertError."""
    if not re.match(r"^(https?|file)://", url, re.I):
        raise ConvertError("not a URL (expected http://, https:// or file://)")
    request = Request(url, headers={
        "User-Agent": UA,
        "Accept": "text/html,application/xhtml+xml,text/plain;q=0.9,*/*;q=0.5",
        "Accept-Language": "en;q=0.9,*;q=0.5",
    })
    try:
        with urlopen(request, timeout=timeout) as response:
            raw = response.read(MAX_DOWNLOAD + 1)
            final_url = response.geturl()
            content_type = response.headers.get_content_type()
            charset = response.headers.get_content_charset()
    except HTTPError as exc:
        raise ConvertError(f"HTTP {exc.code} for {url}") from exc
    except URLError as exc:
        raise ConvertError(f"network error for {url}: {exc.reason}") from exc
    except OSError as exc:
        raise ConvertError(f"could not read {url}: {exc}") from exc
    if len(raw) > MAX_DOWNLOAD:
        raise ConvertError(f"page is larger than {MAX_DOWNLOAD // (1024 * 1024)} MB")
    if content_type and not (content_type.startswith("text/") or content_type in
                             ("application/xhtml+xml", "application/xml")):
        raise ConvertError(f"not a text page ({content_type})")
    # file:// (and some servers) label HTML as octet-stream or text/plain.
    head = raw[:512].lstrip().lower()
    if final_url.lower().split("?")[0].endswith((".html", ".htm", ".xhtml")) or \
            head.startswith((b"<!doctype html", b"<html", b"<?xml")):
        content_type = "text/html"
    text = _decode(raw, f"charset={charset}" if charset else None)
    return text, final_url, content_type


# ------------------------------------------------------------------ article

def slugify(text: str, max_len: int = 48) -> str:
    normalized = unicodedata.normalize("NFKD", text or "")
    ascii_text = normalized.encode("ascii", "ignore").decode("ascii")
    slug = re.sub(r"[^a-zA-Z0-9]+", "-", ascii_text).strip("-").lower()
    slug = slug[:max_len].rstrip("-")
    return slug or "article"


def article_filename(title: str, when: _dt.datetime | None = None) -> str:
    when = when or _dt.datetime.now(_dt.timezone.utc)
    return f"{when:%Y%m%d-%H%M%S}-{slugify(title)}.txt"


def render_article(title: str, source: str, body: str, saved: int | None = None) -> str:
    title = clean_text(title).replace("\n", " ").strip() or "Untitled article"
    body = clean_text(body)[:MAX_BODY].strip()
    saved = int(time.time()) if saved is None else int(saved)
    lines = [title]
    if source:
        lines.append(f"source: {source.strip()}")
    lines.append(f"saved: {saved}")
    return "\n".join(lines) + "\n\n" + body + "\n"


def word_count(body: str) -> int:
    return len(re.findall(r"\S+", body))


def reading_minutes(words: int) -> int:
    return max(1, math.ceil(words / 220)) if words else 0


def unique_path(directory: Path, name: str) -> Path:
    path = directory / name
    if not path.exists():
        return path
    stem, suffix = path.stem, path.suffix
    for n in range(2, 1000):
        candidate = directory / f"{stem}-{n}{suffix}"
        if not candidate.exists():
            return candidate
    raise ConvertError(f"too many files named like {name}")


def _from_local_file(path: Path, title: str | None, source: str | None, engine: str):
    try:
        text = path.read_text(encoding="utf-8-sig", errors="replace")
    except OSError as exc:
        raise ConvertError(f"could not read {path}: {exc}") from exc
    if path.suffix.lower() in (".html", ".htm", ".xhtml"):
        body = extract_html(text, engine)
        final_title = title or extract_title(text, path.stem)
        final_source = source or path.resolve().as_uri()
    else:
        # A plain text / markdown file: line 1 is the title, then the same
        # optional source:/saved: header lines the device understands.
        lines = text.replace("\r\n", "\n").replace("\r", "\n").split("\n")
        if lines and lines[0].lstrip().lower().startswith("title:"):
            first = lines[0].split(":", 1)[1].strip()
            lines = lines[1:]
        else:
            first = lines[0].strip() if lines else ""
            lines = lines[1:]
        final_title = title or first or path.stem
        final_source = source or ""
        kept: list[str] = []
        in_header = True
        for line in lines:
            stripped = line.strip()
            low = stripped.lower()
            if in_header:
                if low.startswith(("source:", "src:", "url:")):
                    if not final_source:
                        final_source = stripped.split(":", 1)[1].strip()
                    continue
                if low.startswith(("saved:", "saved_at:", "date:", "author:", "words:")):
                    continue
                if not stripped:
                    continue
                in_header = False
            kept.append(line)
        body = clean_text("\n".join(kept))
    return final_title, final_source, body


def load_source(source: str, title: str | None, engine: str) -> tuple[str, str, str]:
    """Returns (title, source_url, body) for a URL or a local file."""
    path = Path(source)
    if path.exists() and path.is_file():
        final_title, final_source, body = _from_local_file(path, title, None, engine)
        return final_title, final_source, body

    markup, final_url, content_type = fetch(source)
    if content_type and content_type == "text/plain":
        body = clean_text(markup)
        stem = Path(urlparse(final_url).path).stem.replace("-", " ").replace("_", " ").strip()
        final_title = title or (stem.title() if stem else final_url)
    else:
        body = extract_html(markup, engine)
        fallback = Path(urlparse(final_url).path).stem.replace("-", " ").replace("_", " ").strip()
        final_title = title or extract_title(markup, fallback.title() if fallback else final_url)
    if not body:
        raise ConvertError("the page has no readable text")
    return final_title, final_url, body


def convert(source: str, out_dir: Path, title: str | None = None, source_override: str | None = None,
            engine: str = "auto", saved: int | None = None) -> Path:
    final_title, final_source, body = load_source(source, title, engine)
    if source_override:
        final_source = source_override
    article = render_article(final_title, final_source, body, saved=saved)
    out_dir.mkdir(parents=True, exist_ok=True)
    path = unique_path(out_dir, article_filename(final_title))
    path.write_text(article, encoding="utf-8", newline="\n")
    return path


# -------------------------------------------------------------------- watch

URL_RE = re.compile(r"^(https?|file)://\S+$", re.I)


def _urls_in(text: str) -> list[str]:
    urls: list[str] = []
    for line in text.replace("\r\n", "\n").split("\n"):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        if line.upper().startswith("URL="):          # .url / InternetShortcut
            line = line.split("=", 1)[1].strip()
        if URL_RE.match(line):
            urls.append(line)
    return urls


def _move(path: Path, target_dir: Path) -> None:
    target_dir.mkdir(parents=True, exist_ok=True)
    target = unique_path(target_dir, path.name)
    shutil.move(str(path), str(target))


def process_drop(path: Path, out_dir: Path, done_dir: Path, failed_dir: Path, args) -> int:
    """Converts one watched file. Returns 0 on success, 1 on failure."""
    try:
        text = path.read_text(encoding="utf-8-sig", errors="replace")[:MAX_BODY]
    except OSError as exc:
        print(f"  ! {path.name}: {exc}", file=sys.stderr)
        return 1

    urls = _urls_in(text)
    written: list[Path] = []
    try:
        if urls:
            for url in urls:
                written.append(convert(url, out_dir, title=None, engine=args.engine))
        elif path.suffix.lower() in (".html", ".htm", ".xhtml"):
            body = extract_html(text, args.engine)
            title = extract_title(text, path.stem)
            article = render_article(title, path.resolve().as_uri(), body)
            out_dir.mkdir(parents=True, exist_ok=True)
            target = unique_path(out_dir, article_filename(title))
            target.write_text(article, encoding="utf-8", newline="\n")
            written.append(target)
        else:
            title, source, body = _from_local_file(path, None, None, args.engine)
            if not body:
                raise ConvertError("the file has no text")
            article = render_article(title, source, body)
            out_dir.mkdir(parents=True, exist_ok=True)
            target = unique_path(out_dir, article_filename(title))
            target.write_text(article, encoding="utf-8", newline="\n")
            written.append(target)
    except ConvertError as exc:
        failed_dir.mkdir(parents=True, exist_ok=True)
        note = failed_dir / f"{path.name}.error.txt"
        note.write_text(f"{exc}\n", encoding="utf-8")
        _move(path, failed_dir)
        print(f"  ! {path.name}: {exc}", file=sys.stderr)
        return 1

    _move(path, done_dir)
    for item in written:
        words = word_count(item.read_text(encoding="utf-8").split("\n\n", 1)[-1])
        print(f"  + {item} ({words} words, {reading_minutes(words)} min)")
    return 0


def watch(folder: Path, out_dir: Path, args) -> int:
    folder.mkdir(parents=True, exist_ok=True)
    done_dir = folder / "done"
    failed_dir = folder / "failed"
    out_dir.mkdir(parents=True, exist_ok=True)
    print(f"send-to-mos watch: {folder.resolve()}")
    print(f"  drop .url/.txt/.md/.html files there; articles go to {out_dir.resolve()}")
    print(f"  converted inputs move to {done_dir.name}/, failures to {failed_dir.name}/")
    failures = 0
    while True:
        pending = [
            item for item in sorted(folder.iterdir())
            if item.is_file() and not item.name.startswith(".")
            and item.suffix.lower() in (".url", ".txt", ".md", ".markdown", ".htm", ".html", ".xhtml")
            and item.parent == folder
        ]
        for item in pending:
            failures += process_drop(item, out_dir, done_dir, failed_dir, args)
        if args.once:
            break
        try:
            time.sleep(max(0.5, args.interval))
        except KeyboardInterrupt:
            print("\nstopped")
            break
    return 0 if failures == 0 else 1


# --------------------------------------------------------------------- CLI

def _print_next_steps(path: Path, words: int) -> None:
    size = path.stat().st_size
    print(f"\nWrote {path}")
    print(f"  {words:,} words · {reading_minutes(words)} min · {size:,} bytes")
    print("\nPut it on the device")
    print(f"  1. Copy the .txt into the readlater inbox on the SD card:\n"
          f"       {SD_INBOX}")
    print("     (card reader, or the device's USB disk / file transfer mode)")
    print("  2. Open Read later. Newest is first; Done moves it to archive/.")
    print("  The file is plain text: line 1 title, optional source:/saved:, then the article.")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Turn a URL or a local file into a Mos read-later article.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="Example:\n  send.py https://example.com/a --title \"A better title\"\n"
               "  send.py --watch inbox          # convert URLs dropped into ./inbox\n",
    )
    parser.add_argument("source", nargs="?", help="URL or local file")
    parser.add_argument("--title", "-t", help="override the article title")
    parser.add_argument("--source", "-s", dest="source_line", help="override the source: line")
    parser.add_argument("--out", "-o", default=None,
                        help=f"output directory (default: {DEFAULT_OUT})")
    parser.add_argument("--engine", choices=("auto", "trafilatura", "readability", "simple"),
                        default="auto", help="HTML extraction backend (default: auto)")
    parser.add_argument("--saved", type=int, help="epoch for the saved: line (default: now)")
    parser.add_argument("--stdout", action="store_true", help="print the article instead of writing")
    parser.add_argument("--quiet", "-q", action="store_true", help="only print the output path")
    parser.add_argument("--watch", metavar="DIR", help="watch a folder for dropped URLs/files")
    parser.add_argument("--once", action="store_true", help="with --watch: one pass, then exit")
    parser.add_argument("--interval", type=float, default=2.0,
                        help="with --watch: poll interval in seconds (default: 2)")
    parser.add_argument("--version", action="version", version=f"send-to-mos {VERSION}")
    args = parser.parse_args(argv)

    if args.watch:
        out = Path(args.out) if args.out else Path(args.watch) / "out"
        return watch(Path(args.watch), out, args)

    if not args.source:
        parser.error("a URL or file is required (or use --watch DIR)")

    out_dir = Path(args.out) if args.out else DEFAULT_OUT
    try:
        if args.stdout:
            final_title, final_source, body = load_source(args.source, args.title, args.engine)
            if args.source_line:
                final_source = args.source_line
            sys.stdout.write(render_article(final_title, final_source, body, saved=args.saved))
            return 0
        path = convert(args.source, out_dir, title=args.title, source_override=args.source_line,
                       engine=args.engine, saved=args.saved)
    except ConvertError as exc:
        print(f"send-to-mos: {exc}", file=sys.stderr)
        return 1

    if args.quiet:
        print(path)
        return 0
    body = path.read_text(encoding="utf-8").split("\n\n", 1)[-1]
    _print_next_steps(path, word_count(body))
    return 0


if __name__ == "__main__":
    sys.exit(main())
