#!/usr/bin/env python3
"""build_mosdict.py — build a compact `.mosdict` for the Mos Dictionary app.

Source data: Princeton WordNet 3.1 (permissive WordNet License). The script
parses the WordNet database files, groups senses by headword and part of speech,
compresses each entry (raw DEFLATE), and writes a blocked, streamable file.

Format (little-endian, UTF-8, all offsets are byte offsets in the file):

  header (44 bytes)
    0   magic[8]              "MOSDICT1"
    8   u16 version           1
    10  u8  source            1 = WordNet 3.1, 2 = Wiktionary
    11  u8  reserved          0
    12  u32 count             number of headwords
    16  u32 block_count       ceil(count / block_stride)
    20  u32 block_table_offset
    24  u32 index_offset      first front-coded index record
    28  u32 index_size
    32  u32 data_offset
    36  u32 file_size
    40  u16 block_stride      entries per block (this build: 256)
    42  u16 reserved          0

  block table: block_count × 8 bytes
    u32 key                   first 4 bytes of the block's first headword,
                              big-endian, zero padded
    u32 index_offset          file offset of the block's first index record

  front-coded index (one record per headword, in sorted headword order)
    u8  shared                prefix length shared with the previous headword
                              (0 for the first record of each block)
    u8  suffix_len
    u32 record_offset
    u8  suffix[suffix_len]

  entry record at record_offset
    u16 codec                 0 = stored, 1 = raw DEFLATE
    u16 reserved
    u32 raw_len
    u32 data_len
    u8  data[data_len]

  inflated payload
    u8  version               1
    u8  meaning_count
    repeated meaning_count times:
      u8  pos_len
      u8  pos[pos_len]        "noun" | "verb" | "adjective" | "adverb"
      u8  def_count
      repeated def_count times:
        u16 def_len
        u8  def[def_len]      UTF-8
        u16 example_len
        u8  example[example_len]

Usage:
  python3 tools/dict/build_mosdict.py --wordnet /path/to/wordnet/dict \
      --limit 5000 --out apps/dictionary/assets/seed.mosdict
  python3 tools/dict/build_mosdict.py --wordnet /path/to/wordnet/dict \
      --out /tmp/wordnet-full.mosdict

  # or let it download WordNet 3.1 (about 16 MB) into a cache directory:
  python3 tools/dict/build_mosdict.py --download-dir /tmp/wn31 \
      --limit 5000 --out apps/dictionary/assets/seed.mosdict

The seed is the ~N most frequent single-word lemmas (WordNet cntlist counts).
The full file is every single-word lemma in WordNet 3.1. Multi-word lemmas are
skipped because the app's v1 search accepts one word (letters, apostrophe,
hyphen).
"""
import argparse
import os
import struct
import sys
import tarfile
import tempfile
import urllib.request
import zlib
from collections import defaultdict

MAGIC = b"MOSDICT1"
VERSION = 1
SOURCE_WORDNET = 1
HEADER_SIZE = 44
BLOCK_RECORD_SIZE = 8
ENTRY_HEADER_SIZE = 12
DEFAULT_URL = "https://wordnetcode.princeton.edu/wn3.1.dict.tar.gz"

MAX_WORD = 63
MAX_POS = 23
MAX_DEF = 319
MAX_EXAMPLE = 199
MAX_MEANINGS = 4
MAX_DEFS = 4
MAX_RAW = 6144
MAX_DATA = 6144
ALLOWED = set("abcdefghijklmnopqrstuvwxyz'-")

POS_GROUPS = ("noun", "verb", "adjective", "adverb")
DATA_FILES = {
    "noun": "data.noun",
    "verb": "data.verb",
    "adjective": "data.adj",
    "adverb": "data.adv",
}
INDEX_FILES = {
    "noun": "index.noun",
    "verb": "index.verb",
    "adjective": "index.adj",
    "adverb": "index.adv",
}
SS_TYPE = {"n": "noun", "v": "verb", "a": "adjective", "s": "adjective", "r": "adverb"}


def log(message):
    print(message, file=sys.stderr)


def valid_word(word):
    if not word or len(word.encode("utf-8")) > MAX_WORD:
        return False
    return all(c in ALLOWED for c in word)


def truncate_utf8(text, limit):
    data = text.encode("utf-8")
    if len(data) <= limit:
        return text
    return data[:limit].decode("utf-8", "ignore")


def normalize_gloss(gloss):
    return " ".join(gloss.replace("  ", " ").split())


def split_gloss(gloss):
    """WordNet gloss: definition; "example"; "example"."""
    parts = []
    current = []
    in_quote = False
    for ch in gloss:
        if ch == '"':
            in_quote = not in_quote
            current.append(ch)
        elif ch == ";" and not in_quote:
            parts.append("".join(current).strip())
            current = []
        else:
            current.append(ch)
    parts.append("".join(current).strip())
    definitions = []
    examples = []
    for part in parts:
        part = normalize_gloss(part)
        if len(part) >= 2 and part.startswith('"') and part.endswith('"'):
            examples.append(part[1:-1].strip())
        elif part:
            definitions.append(part)
    return (definitions[0] if definitions else ""), (examples[0] if examples else "")


def find_wordnet_dir(download_dir, explicit):
    if explicit:
        candidates = [explicit]
    else:
        candidates = []
        if download_dir:
            candidates.append(download_dir)
            candidates.append(os.path.join(download_dir, "dict"))
    for candidate in candidates:
        if os.path.isfile(os.path.join(candidate, "data.noun")):
            return candidate
    return None


def download_wordnet(download_dir):
    if not download_dir:
        raise SystemExit("build_mosdict: --wordnet not given and no --download-dir")
    os.makedirs(download_dir, exist_ok=True)
    target = find_wordnet_dir(download_dir, None)
    if target:
        log(f"using cached WordNet at {target}")
        return target
    archive = os.path.join(download_dir, "wn3.1.dict.tar.gz")
    if not os.path.isfile(archive):
        log(f"downloading {DEFAULT_URL}")
        urllib.request.urlretrieve(DEFAULT_URL, archive)
    log(f"extracting {archive}")
    with tarfile.open(archive, "r:gz") as tar:
        tar.extractall(download_dir)
    target = find_wordnet_dir(download_dir, None)
    if target is None:
        raise SystemExit("build_mosdict: downloaded archive has no data.noun")
    return target


def load_synsets(wordnet_dir):
    """(pos, offset) -> (lemmas set, definition, example)."""
    synsets = {}
    for pos, name in DATA_FILES.items():
        path = os.path.join(wordnet_dir, name)
        with open(path, encoding="utf-8", errors="replace") as handle:
            for line in handle:
                if not line or line[0].isspace():
                    continue
                head, sep, gloss = line.partition("|")
                if not sep:
                    continue
                fields = head.split()
                if len(fields) < 5:
                    continue
                try:
                    offset = int(fields[0], 16)
                    ss_type = fields[2]
                    w_cnt = int(fields[3], 16)
                except ValueError:
                    continue
                if ss_type not in SS_TYPE:
                    continue
                group = SS_TYPE[ss_type]
                if group != pos:
                    continue
                idx = 4
                lemmas = set()
                for _ in range(w_cnt):
                    if idx + 1 >= len(fields):
                        break
                    lemmas.add(fields[idx].replace("_", " ").lower())
                    idx += 2
                definition, example = split_gloss(gloss)
                if not definition:
                    continue
                key = (pos, offset)
                if key not in synsets:
                    synsets[key] = (lemmas, definition, example)
    return synsets


def load_index(wordnet_dir, synsets):
    """lemma -> {pos: [(definition, example), ...]} in WordNet sense order."""
    senses = defaultdict(lambda: defaultdict(list))
    for pos, name in INDEX_FILES.items():
        path = os.path.join(wordnet_dir, name)
        with open(path, encoding="utf-8", errors="replace") as handle:
            for line in handle:
                if not line or line[0].isspace():
                    continue
                fields = line.split()
                if len(fields) < 4:
                    continue
                lemma = fields[0].replace("_", " ").lower()
                if not valid_word(lemma):
                    continue
                try:
                    synset_cnt = int(fields[2])
                    p_cnt = int(fields[3])
                except ValueError:
                    continue
                at = 4 + p_cnt + 2  # pointers are symbols only; then sense_cnt, tagsense_cnt
                if at + synset_cnt > len(fields):
                    continue
                for i in range(synset_cnt):
                    try:
                        offset = int(fields[at + i], 16)
                    except ValueError:
                        continue
                    synset = synsets.get((pos, offset))
                    if synset is None:
                        continue
                    lemmas, definition, example = synset
                    if lemma not in lemmas:
                        continue
                    bucket = senses[lemma][pos]
                    pair = (definition, example)
                    if pair not in bucket:
                        bucket.append(pair)
    return senses


def load_frequency(wordnet_dir):
    freq = defaultdict(int)
    path = os.path.join(wordnet_dir, "cntlist")
    if not os.path.isfile(path):
        return freq
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            fields = line.split()
            if len(fields) < 2:
                continue
            try:
                count = int(fields[0])
            except ValueError:
                continue
            lemma = fields[1].split("%")[0].replace("_", " ").lower()
            if lemma:
                freq[lemma] += count
    return freq


def build_meanings(senses_for_word, max_meanings=MAX_MEANINGS, max_defs=MAX_DEFS):
    meanings = []
    for pos in POS_GROUPS:
        defs = senses_for_word.get(pos)
        if not defs:
            continue
        trimmed = []
        for definition, example in defs[:max_defs]:
            trimmed.append([truncate_utf8(definition, MAX_DEF), truncate_utf8(example, MAX_EXAMPLE)])
        if trimmed:
            meanings.append([pos, trimmed])
        if len(meanings) >= max_meanings:
            break
    return meanings


def encode_payload(meanings):
    out = bytearray()
    out.append(1)
    out.append(len(meanings))
    for pos, defs in meanings:
        pos_bytes = pos.encode("utf-8")
        out.append(len(pos_bytes))
        out += pos_bytes
        out.append(len(defs))
        for definition, example in defs:
            d = definition.encode("utf-8")
            e = example.encode("utf-8")
            out += struct.pack("<H", len(d))
            out += d
            out += struct.pack("<H", len(e))
            out += e
    return bytes(out)


def fit_payload(meanings):
    """Trim examples/definitions until the payload fits MAX_RAW."""
    while True:
        payload = encode_payload(meanings)
        if len(payload) <= MAX_RAW:
            return payload
        changed = False
        for meaning in reversed(meanings):
            for definition in reversed(meaning[1]):
                if definition[1]:
                    definition[1] = ""
                    changed = True
                    break
            if changed:
                break
        if not changed:
            for meaning in reversed(meanings):
                if meaning[1]:
                    meaning[1].pop()
                    changed = True
                    break
        if not changed and len(meanings) > 1:
            meanings.pop()
            changed = True
        if not changed:
            return None


def make_record(payload):
    compressor = zlib.compressobj(9, zlib.DEFLATED, -15)
    compressed = compressor.compress(payload) + compressor.flush()
    if len(compressed) >= len(payload) or len(compressed) > MAX_DATA:
        codec = 0
        data = payload
    else:
        codec = 1
        data = compressed
    return struct.pack("<HHII", codec, 0, len(payload), len(data)) + data


def prefix_key(word):
    raw = word.encode("utf-8")[:4]
    return int.from_bytes(raw.ljust(4, b"\0"), "big")


def common_prefix(a, b):
    limit = min(len(a), len(b), 255)
    i = 0
    while i < limit and a[i] == b[i]:
        i += 1
    return i


def load_include(path):
    words = []
    if not path:
        return words
    with open(path, encoding="utf-8") as handle:
        for line in handle:
            line = line.split("#", 1)[0].strip().lower()
            if line:
                words.append(line)
    return words


def load_exceptions(wordnet_dir):
    """Irregular inflected form -> base lemma, from WordNet's *.exc lists
    (went -> go, mice -> mouse). The reader's lookup handles regular endings
    itself; these forms are added as headwords that carry the base entry."""
    forms = {}
    for pos in ("noun", "verb", "adj", "adv"):
        path = os.path.join(wordnet_dir, f"{pos}.exc")
        if not os.path.isfile(path):
            continue
        with open(path, encoding="utf-8", errors="replace") as handle:
            for line in handle:
                parts = line.split()
                if len(parts) >= 2 and parts[0] not in forms:
                    forms[parts[0]] = parts[1]
    return forms


def build_entries(senses, frequency, limit, max_meanings=MAX_MEANINGS, max_defs=MAX_DEFS,
                  include=(), exceptions=None):
    words = [w for w in senses.keys() if valid_word(w)]
    if limit and limit > 0:
        words.sort(key=lambda w: (-frequency.get(w, 0), w))
        words = words[:limit]
        for extra in include:
            if extra not in words and extra in senses and valid_word(extra):
                words.append(extra)
    entries = []
    skipped = 0
    for word in words:
        meanings = build_meanings(senses[word], max_meanings, max_defs)
        if not meanings:
            continue
        payload = fit_payload(meanings)
        if payload is None:
            skipped += 1
            continue
        entries.append((word, make_record(payload)))
    if exceptions:
        records = dict(entries)
        added = 0
        for form, base in sorted(exceptions.items()):
            if form not in records and base in records and valid_word(form):
                entries.append((form, records[base]))
                records[form] = records[base]
                added += 1
        log(f"irregular forms added: {added}")
    entries.sort(key=lambda item: item[0].encode("utf-8"))
    return entries, skipped


def build_file(entries, stride):
    if not entries:
        raise SystemExit("build_mosdict: no entries")
    if stride < 1:
        raise SystemExit("build_mosdict: stride must be >= 1")
    count = len(entries)
    block_count = (count + stride - 1) // stride
    index_offset = HEADER_SIZE + block_count * BLOCK_RECORD_SIZE

    # Pass 1: index size (record offsets do not affect record sizes).
    def encode_index(record_offsets):
        chunks = []
        block_offsets = []
        prev = ""
        index_at = index_offset
        for i, (word, _record) in enumerate(entries):
            if i % stride == 0:
                prev = ""
                block_offsets.append(index_at)
            shared = common_prefix(prev, word)
            suffix = word[shared:].encode("utf-8")
            chunk = bytes([shared, len(suffix)]) + struct.pack("<I", record_offsets[i]) + suffix
            chunks.append(chunk)
            index_at += len(chunk)
            prev = word
        return b"".join(chunks), block_offsets

    zero_offsets = [0] * count
    index_bytes, block_offsets = encode_index(zero_offsets)
    data_offset = index_offset + len(index_bytes)

    record_offsets = []
    at = data_offset
    for _word, record in entries:
        record_offsets.append(at)
        at += len(record)
    file_size = at
    index_bytes, block_offsets = encode_index(record_offsets)
    if len(index_bytes) != data_offset - index_offset:
        raise SystemExit("build_mosdict: index size changed between passes")
    if block_offsets[0] != index_offset:
        raise SystemExit("build_mosdict: first block offset is wrong")

    block_table = bytearray()
    for b in range(block_count):
        word = entries[b * stride][0]
        block_table += struct.pack("<II", prefix_key(word), block_offsets[b])

    header = struct.pack(
        "<8sHBBIIIIIIIHH",
        MAGIC,
        VERSION,
        SOURCE_WORDNET,
        0,
        count,
        block_count,
        HEADER_SIZE,
        index_offset,
        len(index_bytes),
        data_offset,
        file_size,
        stride,
        0,
    )
    if len(header) != HEADER_SIZE:
        raise SystemExit(f"build_mosdict: header is {len(header)} bytes, expected {HEADER_SIZE}")
    return header + bytes(block_table) + index_bytes + b"".join(record for _w, record in entries)


def verify_file(path, sample=12):
    data = open(path, "rb").read()
    if len(data) < HEADER_SIZE:
        raise SystemExit("verify: short file")
    (magic, version, source, reserved, count, block_count, block_table_offset,
     index_offset, index_size, data_offset, file_size, stride, reserved2) = struct.unpack(
        "<8sHBBIIIIIIIHH", data[:HEADER_SIZE])
    if magic != MAGIC or version != VERSION:
        raise SystemExit("verify: bad magic/version")
    if file_size != len(data):
        raise SystemExit(f"verify: header file_size {file_size} != {len(data)}")
    if block_count != (count + stride - 1) // stride:
        raise SystemExit("verify: block count")
    if block_table_offset != HEADER_SIZE:
        raise SystemExit("verify: block table offset")
    if index_offset != HEADER_SIZE + block_count * BLOCK_RECORD_SIZE:
        raise SystemExit("verify: index offset")

    # Decode the full index into (word, offset) pairs.
    entries = []
    block_offsets = []
    prev = ""
    at = index_offset
    for i in range(count):
        if i % stride == 0:
            prev = ""
            block_offsets.append(at)
        shared, suffix_len = data[at], data[at + 1]
        record_offset = struct.unpack("<I", data[at + 2:at + 6])[0]
        at += 6
        suffix = data[at:at + suffix_len].decode("utf-8")
        at += suffix_len
        word = prev[:shared] + suffix
        entries.append((word, record_offset))
        prev = word
    if at != data_offset:
        raise SystemExit(f"verify: index ended at {at}, data starts at {data_offset}")
    if data_offset != index_offset + index_size:
        raise SystemExit("verify: data offset does not follow the index")
    if entries != sorted(entries, key=lambda item: item[0].encode("utf-8")):
        raise SystemExit("verify: index is not sorted")
    for b in range(block_count):
        key, stored_off = struct.unpack(
            "<II", data[HEADER_SIZE + b * BLOCK_RECORD_SIZE:HEADER_SIZE + (b + 1) * BLOCK_RECORD_SIZE])
        if key != prefix_key(entries[b * stride][0]) or stored_off != block_offsets[b]:
            raise SystemExit(f"verify: block table mismatch at block {b}")
    picks = sorted(set([0, count - 1] + [i * max(1, count // sample) for i in range(sample)]))
    for index in picks:
        if not 0 <= index < count:
            continue
        word, offset = entries[index]
        codec, _r, raw_len, data_len = struct.unpack("<HHII", data[offset:offset + ENTRY_HEADER_SIZE])
        payload = data[offset + ENTRY_HEADER_SIZE:offset + ENTRY_HEADER_SIZE + data_len]
        if codec == 1:
            payload = zlib.decompress(payload, -15)
        if len(payload) != raw_len or payload[0] != 1:
            raise SystemExit(f"verify: bad record for {word}")
        meanings = payload[1]
        at2 = 2
        for _ in range(meanings):
            pos_len = payload[at2]
            at2 += 1 + pos_len
            def_count = payload[at2]
            at2 += 1
            for _d in range(def_count):
                def_len = struct.unpack("<H", payload[at2:at2 + 2])[0]
                at2 += 2 + def_len
                ex_len = struct.unpack("<H", payload[at2:at2 + 2])[0]
                at2 += 2 + ex_len
        if at2 != len(payload):
            raise SystemExit(f"verify: trailing payload bytes for {word}")
    return count, entries, len(data)


def main():
    parser = argparse.ArgumentParser(description="Build a Mos .mosdict from WordNet 3.1")
    parser.add_argument("--wordnet", help="WordNet dict directory (with data.noun)")
    parser.add_argument("--download-dir", help="download/extract WordNet 3.1 here if needed")
    parser.add_argument("--out", required=True, help="output .mosdict path")
    parser.add_argument("--limit", type=int, default=0,
                        help="keep the N most frequent lemmas (0 = full dictionary)")
    parser.add_argument("--stride", type=int, default=256, help="entries per index block")
    parser.add_argument("--max-meanings", type=int, default=MAX_MEANINGS,
                        help="parts of speech kept per entry")
    parser.add_argument("--max-defs", type=int, default=MAX_DEFS,
                        help="definitions kept per part of speech")
    parser.add_argument("--include", help="text file of headwords to add even if outside --limit")
    parser.add_argument("--no-verify", action="store_true", help="skip the read-back check")
    parser.add_argument("--no-exceptions", action="store_true",
                        help="do not add irregular forms (went, mice) from WordNet's *.exc lists")
    args = parser.parse_args()

    wordnet = find_wordnet_dir(args.download_dir, args.wordnet)
    if wordnet is None:
        wordnet = download_wordnet(args.download_dir)
    log(f"WordNet: {wordnet}")

    synsets = load_synsets(wordnet)
    log(f"synsets: {len(synsets)}")
    senses = load_index(wordnet, synsets)
    log(f"lemmas with senses: {len(senses)}")
    frequency = load_frequency(wordnet)
    log(f"frequency lemmas: {len(frequency)}")

    entries, skipped = build_entries(senses, frequency, args.limit, args.max_meanings, args.max_defs,
                                     load_include(args.include),
                                     None if args.no_exceptions else load_exceptions(wordnet))
    log(f"entries: {len(entries)} (skipped oversized: {skipped})")
    if not entries:
        raise SystemExit("build_mosdict: no entries")
    content = build_file(entries, args.stride)
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as handle:
        handle.write(content)

    count, _entries, size = (0, None, len(content))
    if not args.no_verify:
        count, _entries, size = verify_file(args.out)
    words = [w for w, _ in entries]
    print(f"{args.out}: {size} bytes, {len(entries)} entries, "
          f"{(len(entries) + args.stride - 1) // args.stride} blocks, "
          f"first={words[0]!r} last={words[-1]!r}")
    if args.limit:
        top = sorted(entries, key=lambda item: (-frequency.get(item[0], 0), item[0]))[:5]
        log("most frequent in this build: " + ", ".join(f"{w}({frequency.get(w, 0)})" for w, _ in top))


if __name__ == "__main__":
    main()
