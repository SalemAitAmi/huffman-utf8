```
# Stage 0 — prove the *existing* design before touching the alphabet.
#   (tag the current tree first; `--alphabet byte --limit 0` is the
#    byte-for-byte equivalent of the original coder.)
git tag pre-utf8
make tools corpus
make verify                 # CLI: full matrix, exits non-zero on any diff
python3 ui/app.py           # or: make ui  →  http://localhost:5000  → "Verify (diff)"

# Stage 1 — automated reports, rendered in the UI
make reports                # reports/gprof.txt, cachegrind.out/.txt, callgrind, massif
#   ...or open the "Profile" tab: pick tool + workload + corpus case, hit Run.

# Stage 2/3 — the new coder
./huffman encode doc.txt doc.huf --verbose
#   alphabet   : utf8
#                est: utf8 124533 B vs byte 198211 B
#   symbols    : 1543 unique, 204123 emitted (escapes 0, multibyte 98211)
#   code length: max 15 (limit 15)
#   strategy   : ext  hw=11  P(len>hw)=0.4123%
./huffman decode doc.huf doc.out --verbose
diff doc.txt doc.out && echo OK

# sweeps
./huffman bench corpus/utf8_cjk.txt --reps 10 | jq
for hw in 8 9 10 11 12 13; do ./huffman decode doc.huf /tmp/o --hwidth $hw --verbose 2>&1 | head -3; done
```


```
make clean && make tools                 # SYMS=4096 default
make corpus                              # generates in/ (deterministic, idempotent)
make fetch MAX_BYTES=8388608             # optional: e-books, wiki, tatoeba, CC WET, HTML
make verify                              # tiered; in/<rel> vs out/dec/<rel>
make ui                                  # Inputs tab shows the whole tree + status
```