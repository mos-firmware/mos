#!/usr/bin/env python3
"""Tests for send-to-mos. No network, no optional dependencies.

    python tools/send-to-mos/test_send.py
"""
import argparse
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import send  # noqa: E402

HTML = """<!doctype html>
<html><head>
  <title>Fallback title | Example News</title>
  <meta property="og:title" content="The Quiet Web &amp; You">
  <meta charset="utf-8">
</head>
<body>
  <nav><a href="/">Home</a> <a href="/world">World</a></nav>
  <script>window.ads = "should not appear";</script>
  <article>
    <h1>The Quiet Web</h1>
    <p>First paragraph &amp; an entity.</p>
    <p>Second paragraph with <b>bold</b> and a line<br>break.</p>
    <p>Third paragraph.</p>
  </article>
  <footer>Copyright footer text</footer>
</body></html>
"""


class TextTests(unittest.TestCase):
    def test_clean_text_collapses_blank_runs(self):
        text = send.clean_text("  a  \r\n\r\n\r\n b\t\tc \n\n\n")
        self.assertEqual(text, "a\n\nb c")

    def test_html_to_text_skips_chrome_and_keeps_paragraphs(self):
        text = send.html_to_text(HTML)
        self.assertIn("First paragraph & an entity.", text)
        self.assertIn("Second paragraph with bold and a line", text)
        self.assertNotIn("should not appear", text)
        self.assertNotIn("Home", text)
        self.assertNotIn("Copyright", text)
        self.assertIn("\n\n", text)

    def test_extract_html_prefers_article(self):
        text = send.extract_html(HTML, engine="simple")
        self.assertIn("Third paragraph.", text)
        self.assertLess(text.index("First paragraph"), text.index("Third paragraph"))

    def test_extract_title_prefers_og(self):
        self.assertEqual(send.extract_title(HTML), "The Quiet Web & You")

    def test_extract_title_trims_site_suffix(self):
        head = "<html><head><title>A long enough article title | Site</title></head></html>"
        self.assertEqual(send.extract_title(head), "A long enough article title")

    def test_render_article_header(self):
        out = send.render_article("A title", "https://example.com/x", "Body text.", saved=1700000000)
        lines = out.split("\n")
        self.assertEqual(lines[0], "A title")
        self.assertEqual(lines[1], "source: https://example.com/x")
        self.assertEqual(lines[2], "saved: 1700000000")
        self.assertEqual(lines[3], "")
        self.assertTrue(out.endswith("Body text.\n"))

    def test_render_article_without_source(self):
        out = send.render_article("T", "", "B", saved=1)
        self.assertNotIn("source:", out)

    def test_slug_and_filename(self):
        self.assertEqual(send.slugify("The Quiet Web: A Story!"), "the-quiet-web-a-story")
        self.assertEqual(send.slugify("你好"), "article")
        import datetime as dt
        when = dt.datetime(2026, 12, 14, 9, 30, 5, tzinfo=dt.timezone.utc)
        self.assertEqual(send.article_filename("Hello World", when),
                         "20261214-093005-hello-world.txt")

    def test_unique_path(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            (out / "a.txt").write_text("x", encoding="utf-8")
            self.assertEqual(send.unique_path(out, "a.txt").name, "a-2.txt")

    def test_local_text_file_keeps_headers(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "note.txt"
            src.write_text(
                "A local note\n"
                "source: https://example.com/note\n"
                "saved: 1700000000\n\n"
                "Body of the note.\n",
                encoding="utf-8")
            title, source, body = send._from_local_file(src, None, None, "auto")
            self.assertEqual(title, "A local note")
            self.assertEqual(source, "https://example.com/note")
            self.assertEqual(body, "Body of the note.")

    def test_convert_local_html(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "page.html"
            src.write_text(HTML, encoding="utf-8")
            out = Path(tmp) / "inbox"
            path = send.convert(str(src), out, engine="simple", saved=1700000000)
            text = path.read_text(encoding="utf-8")
            self.assertTrue(text.startswith("The Quiet Web & You\nsource: file://"))
            self.assertIn("saved: 1700000000", text)
            self.assertIn("First paragraph & an entity.", text)
            self.assertNotIn("should not appear", text)


class WatchTests(unittest.TestCase):
    def test_watch_once_url_and_text(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            page = root / "page.html"
            page.write_text(HTML, encoding="utf-8")
            inbox = root / "inbox"
            inbox.mkdir()
            (inbox / "one.url").write_text(f"URL={page.as_uri()}\n", encoding="utf-8")
            (inbox / "two.txt").write_text(
                "Dropped text article\n\nA paragraph from a dropped file.\n", encoding="utf-8")

            args = argparse.Namespace(engine="simple", interval=0.5, once=True)
            rc = send.watch(inbox, inbox / "out", args)
            self.assertEqual(rc, 0)

            out = sorted((inbox / "out").glob("*.txt"))
            self.assertEqual(len(out), 2, [p.name for p in out])
            titles = sorted(p.read_text(encoding="utf-8").split("\n")[0] for p in out)
            self.assertEqual(titles, ["Dropped text article", "The Quiet Web & You"])
            self.assertTrue((inbox / "done" / "one.url").exists())
            self.assertTrue((inbox / "done" / "two.txt").exists())
            self.assertFalse((inbox / "one.url").exists())
            self.assertFalse((inbox / "two.txt").exists())

    def test_watch_once_failure_moves_to_failed(self):
        with tempfile.TemporaryDirectory() as tmp:
            inbox = Path(tmp) / "inbox"
            inbox.mkdir()
            # A URL that cannot be reached forces the failure path.
            (inbox / "bad.url").write_text("URL=https://127.0.0.1:1/nope\n", encoding="utf-8")
            args = argparse.Namespace(engine="simple", interval=0.5, once=True)
            rc = send.watch(inbox, inbox / "out", args)
            self.assertEqual(rc, 1)
            self.assertTrue((inbox / "failed" / "bad.url").exists())
            self.assertTrue(any((inbox / "failed").glob("*.error.txt")))


if __name__ == "__main__":
    unittest.main(verbosity=2)
