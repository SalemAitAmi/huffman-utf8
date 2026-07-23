# in/ — test inputs
Drop anything you like in here.  The layout is the only contract:
    in/<category>/<name>.<ext>      →  out/enc/<category>/<name>.<ext>.huf
                                    →  out/dec/<category>/<name>.<ext>
    in/<name>.<ext>                 →  out/enc/<name>.<ext>.huf   (category "custom")
`out/` is fully regenerable (`make clean-out`).  `in/` is never touched by
make.  Profiler artefacts go to `reports/`, never to `out/`.
## Categories
This is an **order-0** coder: it only ever sees the symbol histogram.
Repetition is irrelevant — concatenating a file with itself does not change
its ratio, only the header amortisation.  So "redundancy" here means
histogram skew.
| dir | means | good samples |
|---|---|---|
| `trivial/` | degenerate / boundary | empty, 1 byte, 1 symbol, 8 bytes |
| `high-redundancy/` | strongly peaked histogram | e-books (Gutenberg), logs, telemetry |
| `low-redundancy/` | nearly flat histogram | base64/hex, UUIDs, Common Crawl WET |
| `multilingual/` | large code-point alphabet | subtitles, non-English wiki dumps, CJK, emoji |
| `structured/` | narrow markup + wide payload | JSON, XML, HTML, CSV |
| `worst-case/` | maximal entropy / adversarial | random bytes, random UTF-8, invalid UTF-8 |
## Gotchas
* **Slice UTF-8 at a code-point boundary.** `head -c 8M` on a dump leaves a
  truncated sequence, which becomes a byte-escape symbol.  It still
  round-trips, but it pollutes the case.  `ui/corpus.py --fetch` does this
  correctly; so does:
  `python3 -c "import sys;d=open(sys.argv[1],'rb').read(8<<20);
   [d:=d[:-1] for _ in range(3) if d and d[-1]&0xC0==0x80];
   open(sys.argv[2],'wb').write(d)" big.xml in/multilingual/big.xml`
* **CJK dumps exceed `HUFF_MAX_SYMBOLS=4096`** (ja/zh wiki carry 5k–9k
  distinct code points).  `--alphabet auto` then falls back to byte mode and
  you lose the UTF-8 win.  Build `make tools SYMS=16384` for those.
* `worst-case/random-utf8-409{6,7}.txt` are **cap probes** with an exact
  distinct-code-point count and no trailing newline.  Do not edit them —
  one extra code point defeats the test.
* Big inputs are verified with a reduced config sweep automatically
  (`full` ≤ 1 MiB, `medium` ≤ 64 MiB, `smoke` above).  Override with
  `make verify TIER=full`.