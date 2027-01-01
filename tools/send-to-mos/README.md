# send-to-mos (W14)

Turn a web article or a local file into a Mos **Read later** entry. One command,
one plain-text file, no API keys and no account.

```sh
python send.py https://example.com/the-quiet-web
#   Wrote inbox/20261214-093005-the-quiet-web.txt
#   1,842 words · 9 min · 12.4 KB
```

Then copy that `.txt` into the app's inbox on the SD card:

```
metalio/e-ink/apps/readlater/data/inbox/
```

Use a card reader or the device's USB disk / file-transfer mode. `Read later`
lists the newest first; **Done** moves the file to `archive/`.

## What it writes

```
The Quiet Web
source: https://example.com/the-quiet-web
saved: 1797300000

The article text, paragraphs separated by a blank line.
```

Line 1 is the title (it is what the queue shows). `saved:` is the unix time the
file was created; the reader sorts by it. The file name is a UTC timestamp plus
a slug, so a queue also sorts correctly without the header.

## Extractors

In order, first one that yields text wins:

1. [`trafilatura`](https://github.com/adbar/trafilatura) if installed;
2. [`readability-lxml`](https://github.com/buriy/python-readability) if installed;
3. the built-in stdlib tag stripper (`HTMLParser`, skip script/style/nav/footer,
   prefer `<article>`/`<main>`).

Installing one is optional, but a real extractor handles more sites:

```sh
pip install -r requirements.txt     # trafilatura, readability-lxml
python send.py URL --engine trafilatura
```

`--engine simple` forces the stdlib path. There is **no** `requests` dependency:
fetching uses `urllib`, and `file://` works for local HTML.

## Watch mode

Drop links or files into a folder and let it convert them:

```sh
python send.py --watch inbox
```

- a file whose lines are URLs (`.url`, `InternetShortcut`, or a `.txt` of links)
  is fetched; a `URL=` prefix is accepted;
- a dropped `.html` is extracted; a dropped `.txt`/`.md` is treated as an
  article (first line = title);
- converted outputs go to `inbox/out/`, inputs move to `inbox/done/`, failures
  move to `inbox/failed/` with a `.error.txt` note;
- `--once` runs one pass (good for a scheduled task), `--interval` changes the
  poll (default 2 s).

No watch state file is needed: moving the input is the state.

## Options

```
send.py <url|file> [--title T] [--source URL] [--out DIR]
                   [--engine auto|trafilatura|readability|simple]
                   [--saved EPOCH] [--stdout] [--quiet]
send.py --watch DIR [--out DIR] [--once] [--interval SEC]

--out       output folder (default: ./inbox)
--title     replace the page title
--source    replace the source: line
--stdout    print the article instead of writing a file
```

Exit codes: 0 ok, 1 conversion failed, 2 usage.

## Tests

```sh
python tools/send-to-mos/test_send.py     # no network, no optional deps
```

## Limits and honest notes

- Text only: no images, no tables, no EPUB/PDF. That is the point of the app.
- The device reads the first 128 KB of a file; a very long article is shown
  truncated with a note.
- Extraction quality is the extractor's; `--stdout` is the quick way to check
  before copying a file to the card.
