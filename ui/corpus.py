#!/usr/bin/env python3
"""Corpus management for in/.
Two kinds of case, one contract:
  synthetic   generated here; deterministic (seeded); idempotent.
  real-world  fetched with --fetch, or dropped in by hand.
Nothing downstream cares which is which — the directory layout is the only
contract.  See in/README.md.
Remember that this is an ORDER-0 coder: "redundancy" means histogram skew,
not repetition.  Concatenating a file with itself changes nothing but the
header amortisation.
"""
from __future__ import annotations
import base64, bz2, gzip, io, json, os, random, sys, urllib.request, uuid, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import paths
SEED = 0xC0FFEE
UA   = "huffman-lab/1.0 (corpus fetcher; contact: local dev)"
def _rng(tag):
    """Per-case deterministic RNG.  crc32, not hash(): str hashing is
       salted per process (PYTHONHASHSEED) and would break reproducibility."""
    return random.Random(SEED ^ zlib.crc32(tag.encode()))
def _randbytes(rng, n):
    try:    return rng.randbytes(n)                  # 3.9+
    except AttributeError:
        return bytes(rng.getrandbits(8) for _ in range(n))
# ── shared literals ─────────────────────────────────────────────────────
_LOREM = ("the quick brown fox jumps over the lazy dog. " * 40 +
          "Pack my box with five dozen liquor jugs!\n") * 20
_CJK   = "天地玄黄宇宙洪荒日月盈昃辰宿列张寒来暑往秋收冬藏闰余成岁律吕调阳" * 400
_MIX   = ("Ελληνικά Кириллица العربية עברית हिन्दी ไทย 日本語 한국어 "
          "😀🚀🎉🧪🦀 café naïve — ✓\n") * 300
# ── trivial ─────────────────────────────────────────────────────────────
def _logs():
    rng = _rng("logs")
    lv  = ["INFO", "INFO", "INFO", "WARN", "ERROR", "DEBUG"]
    mod = ["auth", "cache", "db", "http", "lut", "bitstream", "tree", "encode"]
    o = []
    for _ in range(14000):
        o.append("2024-05-%02dT%02d:%02d:%02d.%03dZ %-5s [%s] req id=%08x "
                 "status=%d bytes=%d path=/api/v1/%s\n"
                 % (rng.randint(1, 28), rng.randint(0, 23), rng.randint(0, 59),
                    rng.randint(0, 59), rng.randint(0, 999), rng.choice(lv),
                    rng.choice(mod), rng.getrandbits(32),
                    rng.choice([200, 200, 200, 304, 404, 500]),
                    rng.randint(0, 65535), rng.choice(mod)))
    return "".join(o).encode()
# ── low-redundancy: genuinely flat histograms ───────────────────────────
def _b64():  return base64.b64encode(_randbytes(_rng("b64"), 768 << 10))
def _hexd(): return _randbytes(_rng("hex"), 512 << 10).hex().encode()
def _uuids():
    rng = _rng("uuid")
    return ("\n".join(str(uuid.UUID(int=rng.getrandbits(128)))
                      for _ in range(30000)) + "\n").encode()
# ── structured ──────────────────────────────────────────────────────────
def _records(rng, n):
    first = ["ada", "alan", "grace", "donald", "barbara", "edsger", "claude", "david"]
    last  = ["lovelace", "turing", "hopper", "knuth", "liskov", "dijkstra", "shannon", "huffman"]
    city  = ["Zürich", "São Paulo", "Kraków", "Ōsaka", "Montréal", "Reykjavík", "İzmir"]
    tags  = ["alpha", "beta", "lut", "ext", "canon", "flat", "utf8", "byte"]
    for i in range(n):
        yield {"id": i,
               "name": f"{rng.choice(first).title()} {rng.choice(last).title()}",
               "email": f"{rng.choice(first)}.{rng.choice(last)}{i}@example.org",
               "created_at": f"2024-{rng.randint(1,12):02d}-{rng.randint(1,28):02d}T"
                             f"{rng.randint(0,23):02d}:{rng.randint(0,59):02d}:00Z",
               "active": bool(rng.getrandbits(1)),
               "score": round(rng.uniform(0, 100), 3),
               "city": rng.choice(city),
               "tags": rng.sample(tags, k=rng.randint(1, 4)),
               "notes": " ".join(rng.choice(_LOREM.split()) for _ in range(rng.randint(4, 14)))}
def _json(indent):
    rng = _rng("json")
    recs = list(_records(rng, 4000))
    return json.dumps({"schema": "huffman.test/v1", "records": recs},
                      ensure_ascii=False,
                      indent=(2 if indent else None),
                      separators=None if indent else (",", ":")).encode()
def _xml():
    rng = _rng("xml")
    o = ['<?xml version="1.0" encoding="UTF-8"?>\n<dataset schema="huffman.test/v1">\n']
    for r in _records(rng, 3500):
        o.append(f'  <record id="{r["id"]}" active="{str(r["active"]).lower()}">\n'
                 f'    <name>{r["name"]}</name>\n'
                 f'    <email>{r["email"]}</email>\n'
                 f'    <city>{r["city"]}</city>\n'
                 f'    <score>{r["score"]}</score>\n'
                 f'    <tags>{"".join(f"<tag>{t}</tag>" for t in r["tags"])}</tags>\n'
                 f'    <notes>{r["notes"]}</notes>\n  </record>\n')
    o.append('</dataset>\n')
    return "".join(o).encode()
def _html():
    rng = _rng("html")
    o = ['<!DOCTYPE html>\n<html lang="en"><head><meta charset="utf-8">\n'
         '<title>Huffman test page</title>\n'
         '<style>body{font:14px/1.5 sans-serif}table{border-collapse:collapse}</style>\n'
         '</head><body>\n<h1>Records</h1>\n<table>\n'
         '<tr><th>id</th><th>name</th><th>city</th><th>notes</th></tr>\n']
    for r in _records(rng, 3000):
        o.append(f'<tr><td>{r["id"]}</td><td><a href="/u/{r["id"]}">{r["name"]}</a></td>'
                 f'<td>{r["city"]}</td><td class="notes">{r["notes"]}</td></tr>\n')
    o.append('</table>\n</body></html>\n')
    return "".join(o).encode()
def _csv():
    rng = _rng("csv")
    o = ["id,name,email,created_at,active,score,city,tags,notes\n"]
    for r in _records(rng, 6000):
        o.append(f'{r["id"]},"{r["name"]}",{r["email"]},{r["created_at"]},'
                 f'{int(r["active"])},{r["score"]},"{r["city"]}","{" ".join(r["tags"])}",'
                 f'"{r["notes"]}"\n')
    return "".join(o).encode()
# ── worst case ──────────────────────────────────────────────────────────
def _rand_ascii():
    rng = _rng("rascii")
    return bytes(rng.choices(range(32, 127), k=1 << 20))
def _rand_utf8(ndistinct, tag, hi=0x10000, reps=40):
    """Uniform over exactly `ndistinct` valid scalar values.  Every code
       point appears at least once (seed the sequence with a permutation),
       so the distinct count is exact — these are cap-boundary probes.
       NOTE: no newline, no padding: one extra code point would change the
       distinct count and defeat the boundary test."""
    rng, pool = _rng(tag), set()
    while len(pool) < ndistinct:
        c = rng.randrange(0x21, hi)
        if 0xD800 <= c <= 0xDFFF:           # surrogates are not scalar values
            continue
        pool.add(c)
    pool = sorted(pool)
    seq = list(pool) + [rng.choice(pool) for _ in range(ndistinct * (reps - 1))]
    rng.shuffle(seq)
    return "".join(chr(c) for c in seq).encode()
SYNTHETIC = {
    # ── degenerate / boundary ───────────────────────────────────────────
    "trivial/empty.bin":              lambda: b"",
    "trivial/single-byte.bin":        lambda: b"A",
    "trivial/tiny.txt":               lambda: b"huffman\n",          # N < 2^hw -> canon
    "trivial/one-symbol.txt":         lambda: b"A" * 100_000,        # nsym == 1
    "trivial/two-symbols.txt":        lambda: b"AB" * 50_000,        # Kraft == 1 at len 1
    "trivial/one-codepoint-4byte.txt": lambda: "🦀".encode() * 20_000,
    # ── peaked histograms ───────────────────────────────────────────────
    "high-redundancy/lorem-repeated.txt": lambda: _LOREM.encode(),
    "high-redundancy/log-lines.txt":      _logs,
    "high-redundancy/skewed-99pct.bin":   lambda: (b"a" * 9900 + bytes(range(1, 101))) * 8,
    "high-redundancy/nul-runs.bin":       lambda: (b"\x00" * 1000 + b"data") * 200,
    # ── flat histograms ─────────────────────────────────────────────────
    "low-redundancy/base64-random.txt": _b64,      # 64 symbols, uniform -> ~75%
    "low-redundancy/hex-random.txt":    _hexd,     # 16 symbols, uniform -> ~50%
    "low-redundancy/uuid-list.txt":     _uuids,    # 17 symbols, near-uniform
    # ── large code-point alphabets ──────────────────────────────────────
    "multilingual/cjk-classic.txt":   lambda: _CJK.encode(),
    "multilingual/mixed-scripts.txt": lambda: _MIX.encode(),
    "multilingual/bom-prefixed.txt":  lambda: b"\xef\xbb\xbf" + _LOREM.encode()[:4096],
    "multilingual/utf8-all-lengths.txt": lambda: "Aé中🦀".encode() * 40_000,
    # ── structured ──────────────────────────────────────────────────────
    "structured/records.json":     lambda: _json(indent=True),
    "structured/records.min.json": lambda: _json(indent=False),
    "structured/records.xml":      _xml,
    "structured/records.html":     _html,
    "structured/records.csv":      _csv,
    # ── adversarial ─────────────────────────────────────────────────────
    "worst-case/random-bytes.bin":       lambda: _randbytes(_rng("rb"), 1 << 20),
    "worst-case/all-bytes-uniform.bin":  lambda: bytes(range(256)) * 256,
    "worst-case/random-ascii.txt":       _rand_ascii,
    "worst-case/invalid-utf8.bin":       lambda: (b"\xff\xfe" + _LOREM.encode()[:512] +
                                                  b"\xc3" + b"\xc0\xaf" + b"\xed\xa0\x80" +
                                                  b"\x80" * 16),
    # cap probes: exactly HUFF_MAX_SYMBOLS, and one over.
    "worst-case/random-utf8-4096.txt":  lambda: _rand_utf8(4096, "u4096"),
    "worst-case/random-utf8-4097.txt":  lambda: _rand_utf8(4097, "u4097", reps=2),
    "worst-case/random-utf8-full.txt":  lambda: _rand_utf8(20000, "ufull",
                                                           hi=0x110000, reps=8),
}
# ── real-world fetch (convenience; the layout is the real contract) ─────
CC_CRAWL = "CC-MAIN-2024-10"        # crawl ids go stale: bump as needed
FETCH = [
    dict(rel="high-redundancy/pg2600-war-and-peace.txt",
         url="https://www.gutenberg.org/cache/epub/2600/pg2600.txt",
         note="Project Gutenberg, public domain. Peaked histogram, ~4.4 b/char."),
    dict(rel="high-redundancy/pg84-frankenstein.txt",
         url="https://www.gutenberg.org/cache/epub/84/pg84.txt",
         note="Project Gutenberg, public domain."),
    dict(rel="multilingual/jawiki-abstracts.xml",
         url="https://dumps.wikimedia.org/jawiki/latest/jawiki-latest-abstract1.xml.gz",
         decomp="gzip",
         note="CC BY-SA. CJK + XML. >4096 distinct code points: build SYMS=16384."),
    dict(rel="multilingual/ruwiki-abstracts.xml",
         url="https://dumps.wikimedia.org/ruwiki/latest/ruwiki-latest-abstract1.xml.gz",
         decomp="gzip", note="CC BY-SA. Cyrillic: ~2-byte code points throughout."),
    dict(rel="multilingual/tatoeba-jpn-sentences.tsv",
         url="https://downloads.tatoeba.org/exports/per_language/jpn/jpn_sentences.tsv.bz2",
         decomp="bz2", note="CC BY 2.0 FR. Subtitle-like short sentences."),
    dict(rel="structured/wikipedia-huffman-coding.html",
         url="https://en.wikipedia.org/wiki/Huffman_coding",
         note="CC BY-SA. Real HTML: markup + prose + maths entities."),
    dict(rel="low-redundancy/commoncrawl-wet-sample.txt",
         special="cc_wet", note="Common Crawl WET (plain text). Wide alphabet, long tail."),
]
def _open(url):
    return urllib.request.urlopen(
        urllib.request.Request(url, headers={"User-Agent": UA,
                                            "Accept-Encoding": "identity"}),
        timeout=120)
def _truncate_utf8(data, n):
    """Slice to <= n bytes WITHOUT splitting a sequence.  A naive head -c
       leaves a truncated lead byte, which the coder turns into an escape
       symbol: harmless but it pollutes the case's intent."""
    if len(data) <= n:
        return data
    cut = n
    while cut > 0 and (data[cut] & 0xC0) == 0x80:   # back off continuations
        cut -= 1
    return data[:cut]
def _read_limited(fh, decomp, max_bytes):
    stream = fh
    if decomp == "gzip":
        stream = gzip.GzipFile(fileobj=fh)
    elif decomp == "bz2":
        stream = bz2.BZ2File(fh)
    return stream.read(max_bytes + 4)
def _fetch_cc_wet(max_bytes):
    base = "https://data.commoncrawl.org/"
    with _open(f"{base}crawl-data/{CC_CRAWL}/wet.paths.gz") as fh:
        first = gzip.decompress(fh.read()).decode().splitlines()[0]
    with _open(base + first) as fh:
        return gzip.GzipFile(fileobj=fh).read(max_bytes + 4)
def fetch(max_bytes=8 << 20, force=False, only=None):
    paths.ensure_tree()
    ok = fail = skip = 0
    for spec in FETCH:
        rel = spec["rel"]
        if only and not rel.startswith(only + "/"):
            continue
        p = paths.in_path(rel)
        if os.path.exists(p) and not force:
            print(f"  = {rel}  (present; --force to refetch)"); skip += 1; continue
        try:
            if spec.get("special") == "cc_wet":
                data = _fetch_cc_wet(max_bytes)
            else:
                with _open(spec["url"]) as fh:
                    data = _read_limited(fh, spec.get("decomp"), max_bytes)
            data = _truncate_utf8(data, max_bytes)
            paths.ensure_parent(p)
            with open(p, "wb") as f:
                f.write(data)
            print(f"  + {rel:46s} {len(data):>10,} B   {spec['note']}")
            ok += 1
        except Exception as e:                      # URLs rot; never fatal
            print(f"  ! {rel}: {type(e).__name__}: {e}")
            print(f"      drop the file in in/{os.path.dirname(rel)}/ by hand instead")
            fail += 1
    print(f"\n{ok} fetched, {skip} skipped, {fail} failed")
    return fail
def write_synthetic(force=False, only=None):
    paths.ensure_tree()
    made = skip = 0
    for rel, fn in SYNTHETIC.items():
        if only and not rel.startswith(only + "/"):
            continue
        p = paths.in_path(rel)
        if os.path.exists(p) and not force:
            skip += 1; continue
        paths.ensure_parent(p)
        data = fn()
        with open(p, "wb") as f:
            f.write(data)
        print(f"  + {rel:46s} {len(data):>10,} B")
        made += 1
    print(f"{made} written, {skip} already present (--force to overwrite)")
if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--write", action="store_true", help="generate synthetic cases")
    ap.add_argument("--fetch", action="store_true", help="download real-world samples")
    ap.add_argument("--list",  action="store_true")
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--only", metavar="CATEGORY")
    ap.add_argument("--max-bytes", type=int, default=8 << 20,
                    help="slice fetched files to this size (UTF-8 safe)")
    a = ap.parse_args()
    if a.list:
        for r in paths.list_inputs():
            print(f"{r['category']:16s} {r['rel']:50s} {r['bytes']:>12,} B")
    if a.write:
        write_synthetic(a.force, a.only)
    if a.fetch:
        sys.exit(1 if fetch(a.max_bytes, a.force, a.only) else 0)
    if not (a.list or a.write or a.fetch):
        ap.print_help()