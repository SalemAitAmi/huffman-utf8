# Huffman Lab — order-0 Huffman codec (bytes or UTF-8 code points)

A from-scratch, C99 Huffman **encoder/decoder** with three interchangeable decoders
(table-driven, canonical, bitwise tree walk), an external verification harness, a
profiling pipeline, and a Flask UI for driving all of it.

The coder is deliberately **order-0**: it models a histogram of symbols, not
repetition. Concatenating a file with itself changes nothing except header
amortisation. "High redundancy" here means *histogram skew*, never *repeats*.

---

## 1. Quick start

```sh
make                 # build ./huffman (release)
make corpus          # generate the deterministic synthetic inputs into in/
./huffman encode in/high-redundancy/lorem-repeated.txt out/enc/lorem.huf --verbose
./huffman decode out/enc/lorem.huf out/dec/lorem.txt --verbose
diff in/high-redundancy/lorem-repeated.txt out/dec/lorem.txt && echo round-trip OK
make verify          # the same thing, for the whole corpus, across every config
make ui              # http://localhost:5000
````

---

## 2. Repository layout

```
src/            the codec (C99, no dependencies beyond libc + libm)
  huffman.h     central header: budgets, file format, types, hot inlines
  bitstream.c   LSB-first bit reader/writer over a stdio window
  utf8.c        strict UTF-8 decode/encode + byte-escape pseudo code points
  tree.c        frequency -> code lengths (heap + Kraft length limiting),
                canonical code generation, explicit tree rebuild
  lut.c         decode tables: primary LUT + extension sub-tables +
                canonical (Moffat-Turpin) shared slow path
  encode.c      two-pass encoder: histogram -> alphabet choice -> header -> bits
  decode.c      header parser + the three decoders
  main.c        CLI: encode / decode / bench / dump / info
in/             INPUT CORPUS (user data; never written or deleted by the tools)
out/enc/<rel>.huf   encoded artefacts, mirroring in/
out/dec/<rel>       decoded artefacts, mirroring in/
reports/<run-id>/   profiler + dump + visualiser artefacts (never under out/)
ui/             Flask app (app.py) + path rules (paths.py) + corpus generator
                (corpus.py) + subprocess/diff/verify/profile plumbing (tools.py)
viz/visualize.py    JSON dump -> Graphviz tree + HTML table report
Makefile        build matrix, corpus, verification, profiling reports
```

**`rel` is the contract.** `rel` is always the `in/`-relative path of the
*original* input. `out/enc` and `out/dec` mirror `in/` exactly, so one key
addresses the input, its `.huf`, and its decoded copy.

---

## 3. Architecture

### 3.1 Pipeline

```
                    ┌──────────── encode.c ────────────┐
in/<rel> ──pass 1──►│ byte histogram   (b_cnt-style)   │
                    │ code-point histogram (ASCII lane │
                    │   + open-addressed hash table)   │
                    │ entropy estimate: byte vs utf8   │──► alphabet decision
                    │ tree.c: lengths, Kraft limiting  │──► canonical codes
                    │ stored-fallback check (exact)    │
                    │ header (LE) + symbol table       │
                    └──pass 2: bitstream.c bit packing─┘──► out/enc/<rel>.huf

                    ┌──────────── decode.c ────────────┐
out/enc/<rel>.huf ─►│ header parse + validation        │
                    │ tree.c: regenerate canonical     │
                    │ lut.c:  build decode tables      │
                    │ hot loop: peek -> direct | ext |  │
                    │          canonical slow path      │
                    │ utf8.c: emit bytes               │──► out/dec/<rel>
                    └──────────────────────────────────┘
```

### 3.2 Module responsibilities

| Module        | Owns                                                                 | Never does                   |
| ------------- | -------------------------------------------------------------------- | ---------------------------- |
| `bitstream.c` | 64-bit LSB-first bit accumulator + I/O window                        | interpret symbols            |
| `utf8.c`      | strict UTF-8 (no overlongs/surrogates/>U+10FFFF) + escape mapping    | allocate                     |
| `tree.c`      | Huffman lengths, length limiting, canonical codes, tree rebuild      | touch files                  |
| `lut.c`       | primary/extension/canonical decode tables, cost accounting           | allocate                     |
| `encode.c`    | histogramming, alphabet choice, header writing, bit emission         | verify its own output        |
| `decode.c`    | header validation, decoder dispatch, byte emission                   | delete/refuse output on size mismatch |
| `main.c`      | argv parsing, timing, JSON emission, exit-code mapping               | compression logic            |

### 3.3 Design invariants

* **Static memory.** Every decode table lives in `.bss` (`huff_lut_t` ≈ 300 KiB,
  `huff_tree_t` = 32 B × 2·`HUFF_MAX_SYMBOLS`). The only heap allocations on
  either path are the I/O windows. `make report-massif` exists to keep that true.
* **Single-threaded scratch.** `huff_lut_instance()`, `huff_tree_scratch()` and
  `huff_hdr_scratch()` return *the* global instance. Make them `_Thread_local`
  or caller-owned for MT use.
* **Little-endian on the wire**, independent of the host.
* **The coder never validates itself.** A decoder that refuses to write on a
  size mismatch hides exactly the bugs the external `diff` harness exists to
  find. `decode.c` *reports* a mismatch on stderr and still writes the bytes;
  correctness is established by `ui/tools.py` diffing `in/<rel>` against
  `out/dec/<rel>`.
* **Determinism.** Ties in the Huffman heap break on node index, the length
  limiter is deterministic, and the hash table is iterated in slot order then
  sorted by code point. Same input + same config ⇒ bit-identical `.huf`
  (`ui/tools.py` asserts this).
* **Infallible table build.** `huff_lut_build()` cannot fail: any prefix it
  cannot serve with a sub-table (too wide, too sparse, or the arena is full)
  falls back to the shared canonical decoder.

### 3.4 The decoder's three tiers

`huff_bs_peek(hw)` indexes the primary table once, then:

| Primary entry | `ucFlags`       | Meaning                                                           |
| ------------- | --------------- | ----------------------------------------------------------------- |
| direct        | `0`             | `usValue` = dense symbol index, `ucLength` = code length          |
| extension     | `HUFF_LUT_EXT`  | `usValue` = absolute offset into the `xExt` arena, `ucLength` = sub-table width; consume `hw`, peek again |
| slow          | `HUFF_LUT_SLOW` | consume nothing; run `huff_canon_decode()` (Moffat–Turpin)         |

`P(ext)` / `P(slow)` reported by `--verbose` and `dump` are Kraft-weighted: each
primary slot owns 2^-hw of the code space, so they are exact for a complete code.

### 3.5 Alphabets

* `byte` — 256 symbols, always works.
* `utf8` — dense code-point alphabet; invalid bytes become **byte-escape pseudo
  code points** `HUFF_CP_ESCAPE + b`, so the UTF-8 alphabet round-trips
  arbitrary binary. Capped at `HUFF_MAX_SYMBOLS` distinct code points
  (compile-time, `SYMS=`).
* `auto` (default) — estimates both (exact header cost + order-0 entropy) and
  requires at least one multi-byte sequence before choosing `utf8`, because
  pure-ASCII input encodes identically in byte mode and skips the UTF-8 decode
  at both ends.

### 3.6 File format (all little-endian)

```
offset size field
0      4    magic  "HUFF" (0x46465548)
4      1    version (3)
5      1    flags        bit0 HUFF_F_UTF8, bit1 HUFF_F_STORED
6      1    strategy     0 flat, 1 ext, 2 canon   (hint only)
7      1    hw_hint      encoder's preferred LUT root width (hint only)
8      1    maxlen       longest code length
9      1    reserved (0)
10     2    nsym         number of symbol-table entries (0 when STORED)
12     8    orig_bytes   decoded size in bytes
20     8    n_symbols    number of symbols emitted (== orig_bytes in byte mode)
28     8    comp_bits    payload length in bits
36     …    symbol table: nsym × { varint delta(code point), u8 code length }
…           payload: LSB-first Huffman codes, or raw bytes when HUFF_F_STORED
```

`HUFF_HDR_FIXED == 36` is the header-without-table size; the *stored* decision
compares against it, so keep the three in sync (`huff_read_header`, the header
writer in `encode.c`, and the macro).

`strategy`/`hw_hint` are advisory: the decoder may override them
(`--hwidth`, `--method`) and still decode correctly.

**Stored blocks** are chosen when `hdr_est + ceil(comp_bits/8) >=
HUFF_HDR_FIXED + orig_bytes`. Both terms are exact (not heuristic), which caps
worst-case expansion at +36 bytes.

---

## 4. Naming conventions

FreeRTOS-style: every identifier carries its **scope** and its **type**, so a
variable's role is readable without tracing its uses.

```
[scope prefix][type prefix][DescriptiveName]
      g_          ull        BytesWritten      ->  g_ullBytesWritten
      (none)      px         Lut               ->  pxLut
```

### 4.1 Type prefixes

| Prefix | Type                                                     |
| ------ | -------------------------------------------------------- |
| `c`    | `char` (text)                                            |
| `uc`   | `uint8_t` / `unsigned char`                              |
| `s`    | `int16_t`                                                |
| `us`   | `uint16_t`                                               |
| `l`    | `int` / `int32_t`                                        |
| `ul`   | `uint32_t` / `unsigned`                                  |
| `ll`   | `int64_t`                                                |
| `ull`  | `uint64_t`                                               |
| `sz`   | `size_t`                                                 |
| `d`    | `double`                                                 |
| `b`    | boolean-valued `int` (strictly 0/1)                      |
| `e`    | `int` holding an enum constant (`HUFF_M_*`, `HUFF_S_*`, `HUFF_ALPHA_*`, `HUFF_BS_*`) |
| `x`    | `struct` / typedef'd aggregate (`huff_bs_t`, `FILE`, …)  |

### 4.2 Modifier prefixes (prepended to the type prefix)

| Prefix | Meaning                                                        | Example                    |
| ------ | -------------------------------------------------------------- | -------------------------- |
| `p`    | pointer to                                                     | `pucWindow`, `pxLut`, `pcInPath` |
| `pp`   | pointer to pointer                                             | `ppxFileIn`                |
| `a`    | array of (optional; only where the arrayness matters)          | `aucEmit`                  |

Arrays normally use the element's type prefix and a plural/collective name
(`ulCodePoint[]`, `xNodePool[]`).

### 4.3 Scope prefixes

| Prefix   | Scope                                                          |
| -------- | -------------------------------------------------------------- |
| *(none)* | local variable, function parameter, or struct member           |
| `g_`     | file-scope `static` storage (module global, lives in `.bss`)    |
| `HUFF_`  | macro / compile-time constant (ALL_CAPS)                       |

### 4.4 Functions

| Prefix  | Meaning                                                               |
| ------- | --------------------------------------------------------------------- |
| `huff_` | public API, `snake_case` (declared in `huffman.h`) — unchanged         |
| `prv`   | file-private `static` helper, `prvUpperCamelCase` (`prvReadLe32`)      |

Struct members use the type prefix with no scope prefix (`pxBs->lBitsAvail`).
Rationale: the prefix survives aggressive renaming of the *containing* object,
and `ull`/`l` at the use site is what makes the shift/width arithmetic in
`bitstream.c` and `lut.c` auditable.

---

## 5. Building — the Makefile

```sh
make              # == make all: release binary ./huffman
make tools        # all three binaries: ./huffman ./huffman-pg ./huffman-dbg
make profile      # ./huffman-pg   (-O2 -g -pg, for gprof)
make dbg          # ./huffman-dbg  (-O2 -g, for valgrind)
make clean        # build/ + binaries + gmon.out
make clean-out    # wipe out/enc and out/dec (regenerable)
make distclean    # clean + clean-out + reports/;  in/ is NEVER touched
```

Objects go to `build/{rel,pg,dbg}/%.o`; each variant has its own directory, so
the three binaries never share objects. Every object depends on `src/huffman.h`.

### Toolchain variables

| Variable    | Default                                   | Notes |
| ----------- | ----------------------------------------- | ----- |
| `CC`        | `gcc`                                     | `make CC=clang` works |
| `SYMS`      | `4096`                                    | `-DHUFF_MAX_SYMBOLS`. **Power of two, ≤ 32767.** 4096 ≈ 600 KiB `.bss` (Latin/Cyrillic/logs/JSON); 16384 ≈ 1.3 MiB `.bss` (needed for CJK wiki dumps/subtitles). |
| `CSTD`      | `-std=c99 -D_POSIX_C_SOURCE=200809L`      | `clock_gettime` needs the POSIX macro |
| `CWARN`     | `-Wall -Wextra -Wpedantic`                | |
| `LDLIBS`    | `-lm`                                     | `log2()` in the entropy estimator |
| `REL_FLAGS` | `-O3 -DNDEBUG` (+ `-march=native -mtune=native` on x86_64) | |
| `PG_FLAGS`  | `-O2 -g -pg -fno-omit-frame-pointer`      | |
| `DBG_FLAGS` | `-O2 -g -fno-omit-frame-pointer`          | |

Exceeding `SYMS` distinct code points is **not a bug**: `--alphabet utf8` then
exits 6 (`alphabet-overflow`), and `--alphabet auto` falls back to the byte
alphabet with a `--verbose` note. Rebuild with `make SYMS=16384` to keep the
code-point alphabet.

### Corpus / verification / report targets

| Target              | Does                                                                 |
| ------------------- | -------------------------------------------------------------------- |
| `dirs`              | create the `in/`, `out/enc`, `out/dec`, `reports/` skeleton (`ui/paths.py`) |
| `corpus`            | `python3 ui/corpus.py --write` — deterministic, idempotent synthetic cases |
| `fetch`             | `python3 ui/corpus.py --fetch` — optional real-world downloads (network; URLs rot, failures are non-fatal) |
| `verify`            | `python3 ui/tools.py --verify` — the tiered round-trip matrix         |
| `report-gprof`      | run `huffman-pg bench`, then `gprof` → `reports/gprof.txt`            |
| `report-cachegrind` | cachegrind with `--cache-sim=yes --branch-sim=yes` → `reports/cachegrind.{out,txt,log}` |
| `report-callgrind`  | callgrind → `reports/callgrind.{out,txt}`                             |
| `report-massif`     | massif → `reports/massif.{out,txt}`                                   |
| `reports`           | all four of the above                                                |
| `docs`	            | `doxygen Doxyfile` → `docs/html/index.html` (same invocation as CI)   |
| `ui`                | build release + `python3 ui/app.py` (port 5000)                       |

Knobs: `INPUT=` (default `in/high-redundancy/lorem-repeated.txt`), `REPS=5`,
`TIER=full|medium|smoke`, `ONLY=<category>`, `MAX_BYTES=8388608`.

```sh
make report-gprof INPUT=in/multilingual/cjk-classic.txt REPS=20
make verify TIER=full ONLY=worst-case
make corpus ONLY=trivial
```

`in/` is user data: `clean`, `clean-out` and `distclean` never touch it.

---

## 6. Usage

```
huffman encode <in> <out> [opts]
huffman decode <in> <out> [opts]
huffman bench  <in>       [opts]     # JSON on stdout
huffman dump   <in.huf>   [--json F] # codes + LUT plan, JSON
huffman info   <in.huf>              # human-readable header summary
```

| Option                       | Default       | Meaning |
| ---------------------------- | ------------- | ------- |
| `--alphabet auto\|byte\|utf8`| `auto`        | symbol catalogue (§3.5) |
| `--limit N`                  | `15` (0 ⇒ 24) | max code length, clamped to `[ceil(log2 n), HUFF_MAX_CODE_LEN]` |
| `--hwidth N`                 | header hint   | decoder LUT root width, `1..13`; `0` = obey the hint |
| `--method lut\|bitwise\|canon`| `lut`        | decoder tier to force |
| `--window N`                 | `65536`       | I/O window bytes (min 1024) |
| `--reps N`                   | `1`           | `bench` repetitions |
| `--json FILE`                | —             | write the JSON dump (also after `encode`) |
| `--verbose`                  | off           | stats to **stderr** (stdout stays machine-parseable) |

Examples:

```sh
./huffman encode in/multilingual/cjk-classic.txt out/enc/cjk.huf \
          --alphabet utf8 --limit 15 --json reports/cjk.json --verbose
./huffman decode out/enc/cjk.huf out/dec/cjk.txt --method canon --verbose
./huffman bench  in/worst-case/random-bytes.bin --reps 10 | jq .
./huffman info   out/enc/cjk.huf
```

### Input / output discipline

* stdout: JSON only (`bench`, `dump` without `--json`, `info`'s table).
* stderr: diagnostics and `--verbose` stats.
* `encode` reads its input **twice** (`rewind`) — the input must be seekable
  (a regular file, not a pipe).
* Nothing is written in place; the coder never deletes an input.

---

## 7. Error handling

`HUFF_*` return codes map 1:1 onto distinct process exit codes so a harness can
classify failures without scraping stderr:

| `HUFF_…`          | rc | exit | Typical cause |
| ----------------- | -- | ---- | ------------- |
| `HUFF_OK`         | 0  | 0    | — |
| *(usage)*         |    | 1    | bad argv / unknown command |
| `HUFF_ERR_IO`     | -1 | 2    | open/read/write/`fclose` failure, truncated stream |
| `HUFF_ERR_MEM`    | -2 | 3    | I/O window `malloc` failed |
| `HUFF_ERR_FMT`    | -3 | 4    | bad magic, bad version, unknown flags, impossible code lengths, corrupt payload, symbol-table tripwire |
| `HUFF_ERR_ARG`    | -4 | 5    | reserved for argument validation |
| `HUFF_ERR_ALPHA`  | -5 | 6    | `--alphabet utf8` with > `HUFF_MAX_SYMBOLS` distinct code points (**expected**, not a regression — `ui/tools.py` records it as `XFAIL`) |

Policy notes:

* **Unknown header flags are fatal** (`HUFF_ERR_FMT`). Silently mis-decoding a
  future format is worse than refusing it.
* **A size mismatch at the end of decode is a warning, not an error** — the
  output is still written (see §3.3).
* A corrupt stream makes `huff_canon_decode()` consume one bit and return -1, so
  the loop always makes progress and terminates.

---

## 8. Benchmarking

```sh
./huffman bench in/structured/records.json --reps 5
```

One JSON object on stdout: sizes, ratio, chosen alphabet/strategy/`hw`/`maxlen`,
per-stage seconds (`encode`, `decode_lut`, `decode_bitwise`, `decode_canon`,
each averaged over `--reps`), the matching MB/s (over **original** bytes), and
`static_bytes` (LUT + tree `.bss`). Temporary artefacts are written next to the
input as `<in>.bench.{huf,lut,bw,cn}` and removed.

Timing uses `clock_gettime(CLOCK_MONOTONIC)` on POSIX,
`QueryPerformanceCounter` on Win32, `clock()` elsewhere.

Profiling (`make reports`, or the UI's Profile tab → `reports/<run-id>/`):
gprof (needs `huffman-pg`), cachegrind/callgrind/massif/memcheck (need
`huffman-dbg` + valgrind). `ui/tools.py` parses all of them tolerantly and
derives `est_cycles = Ir + 10·L1miss + 100·LLmiss`, miss rates, and mispredict %.

---

## 9. Verification (`make verify`)

`ui/tools.py` drives the matrix, *outside* the codec:

1. **Determinism**: encode twice with the same config, compare SHA-256
   (inputs ≤ 8 MiB).
2. For each `alphabet × limit`: encode, then for each `hwidth × method`:
   decode into `out/dec/<rel>` and run the real `diff` (then `cmp` for the first
   differing offset + a hex window).
3. **Cross-decoder agreement**: the LUT, canonical and bitwise decoders must
   produce the same SHA-256.
4. Tiers pick the sweep width by file size (`full` ≤ 1 MiB, `medium` ≤ 64 MiB,
   else `smoke`); the default config is run **last** so `out/` is left holding
   default-config artefacts. Files are verified in parallel; configs for one
   file run sequentially (they share `out/enc/<rel>.huf`).

Exit status is non-zero only on real `FAIL`s; `XFAIL` (alphabet overflow) is
expected.

---

## 10. Visuals

```sh
./huffman dump out/enc/cjk.huf --json reports/viz/codes.json
python3 viz/visualize.py reports/viz/codes.json -o reports/viz/ --hwidth 4
```

Produces `huffman_tree.dot` (+ `huffman_tree.png` if graphviz is installed;
skipped above `--tree-max` symbols) and `huffman_tables.html` — the symbol code
table, the primary LUT **run-length collapsed** (8192 entries render as ~100
rows) and every extension sub-table. The UI's Visualize tab renders the same
HTML inside a sandboxed `<iframe srcdoc>`: the document is a full page whose CSS
would otherwise leak into the app, and its symbol labels come from user data.

---

## 11. Gotchas for future me

* `HUFF_MAX_SYMBOLS` must stay a power of two (the hash masks low bits) and
  ≤ 32767 (tree children are `uint16_t` node indices with `HUFF_NIL == 0xFFFF`
  over a pool of `2 × HUFF_MAX_SYMBOLS`).
* `huff_bs_peek(n)` requires `n <= HUFF_BS_PEEK_MAX_BITS` (56); `huff_bs_skip`
  may drive `lBitsAvail` negative at EOF and `huff_bs_refill` heals it.
* `huff_code_t.ulBits` is **stream order** (LSB = first bit emitted); canonical
  comparisons need MSB-first, hence `huff_bit_reverse`.
* `g_lDistinctCodePoints` counts distinct code points for overflow detection
  only; it is *not* the length of the materialised table. Conflating them once
  let an unmaterialised (all-zero) table reach the encoder.
* The scratch instances are global: one encode/decode at a time per process.
