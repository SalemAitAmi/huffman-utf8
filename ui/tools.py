#!/usr/bin/env python3
"""Subprocess plumbing, the external diff harness, the synthetic corpus,
   and tolerant parsers for cachegrind / callgrind / massif / gprof / memcheck.
   Nothing here lives inside the C coder on purpose: the coder always writes
   its output, and correctness is established *externally* by diffing."""
from __future__ import annotations
import hashlib, json, os, re, shutil, subprocess, sys, time
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BINS = {"release": os.path.join(ROOT, "huffman"),
        "pg":      os.path.join(ROOT, "huffman-pg"),
        "dbg":     os.path.join(ROOT, "huffman-dbg")}
VIZ  = os.path.join(ROOT, "viz", "visualize.py")
TOOLS = ("valgrind", "cg_annotate", "callgrind_annotate", "ms_print",
         "gprof", "diff", "cmp", "dot", "python3")
# ───────────────────────── process helpers ──────────────────────────────
def have(t): return shutil.which(t) is not None
def env_report():
    return {
        "binaries": {k: os.path.exists(v) for k, v in BINS.items()},
        "tools": {t: have(t) for t in TOOLS},
        "hint": "make tools   # builds huffman, huffman-pg, huffman-dbg",
    }
def run(cmd, cwd=None, timeout=900):
    t0 = time.perf_counter()
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True,
                           timeout=timeout, errors="replace")
        rc, out, err = p.returncode, p.stdout, p.stderr
    except FileNotFoundError as e:
        rc, out, err = 127, "", f"not found: {e}"
    except subprocess.TimeoutExpired as e:
        rc, out, err = 124, (e.stdout or ""), "timeout"
    return {"cmd": cmd, "rc": rc, "stdout": out, "stderr": err,
            "sec": round(time.perf_counter() - t0, 4)}
def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()
def size(path):
    try: return os.path.getsize(path)
    except OSError: return -1
# ───────────────────────── the diff harness ─────────────────────────────
def _hex_window(path, off, n=16):
    try:
        with open(path, "rb") as f:
            f.seek(max(0, off - n // 2))
            return f.read(n).hex(" ")
    except OSError:
        return ""
def diff_files(a, b):
    """Run the real `diff` (then `cmp` for the offset).  Falls back to
       filecmp where the coreutils are unavailable (Windows)."""
    res = {"a": os.path.basename(a), "b": os.path.basename(b),
           "size_a": size(a), "size_b": size(b),
           "sha_a": sha256(a) if size(a) >= 0 else "",
           "sha_b": sha256(b) if size(b) >= 0 else ""}
    if have("diff"):
        r = run(["diff", "-q", "--", a, b])
        res.update(tool="diff", rc=r["rc"], identical=(r["rc"] == 0),
                   message=(r["stdout"] + r["stderr"]).strip())
    else:
        import filecmp
        ident = filecmp.cmp(a, b, shallow=False)
        res.update(tool="filecmp", rc=0 if ident else 1, identical=ident, message="")
    if not res["identical"]:
        if have("cmp"):
            c = run(["cmp", "--", a, b])
            res["cmp"] = (c["stdout"] + c["stderr"]).strip()
            m = re.search(r"byte (\d+)", res["cmp"])
            if m:
                off = int(m.group(1)) - 1
                res["first_diff_offset"] = off
                res["hex_a"] = _hex_window(a, off)
                res["hex_b"] = _hex_window(b, off)
    return res
# ───────────────────────── synthetic corpus ─────────────────────────────
_LOREM = ("the quick brown fox jumps over the lazy dog. " * 40 +
          "Pack my box with five dozen liquor jugs!\n") * 20
_CJK   = "天地玄黄宇宙洪荒日月盈昃辰宿列张寒来暑往秋收冬藏闰余成岁律吕调阳" * 400
_MIX   = ("Ελληνικά Кириллица العربية עברית हिन्दी ไทย 日本語 한국어 "
          "😀🚀🎉🧪🦀 café naïve — ✓\n") * 300
def corpus():
    cases = {
        "empty":          b"",
        "single_byte":    b"A",
        "one_symbol":     b"A" * 100_000,
        "two_symbols":    b"AB" * 50_000,
        "all_bytes":      bytes(range(256)) * 256,
        "random_64k":     os.urandom(65536),
        "ascii_text":     _LOREM.encode(),
        "utf8_cjk":       _CJK.encode(),
        "utf8_mixed":     _MIX.encode(),
        "utf8_bom":       b"\xef\xbb\xbf" + _LOREM.encode()[:4096],
        # invalid UTF-8: lone continuation, truncated lead, overlong, surrogate
        "invalid_utf8":   (b"\xff\xfe" + _LOREM.encode()[:512] + b"\xc3" +
                           b"\xc0\xaf" + b"\xed\xa0\x80" + b"\x80" * 16),
        "skewed_99pct":   (b"a" * 9900 + bytes(range(1, 101))) * 8,
        "nul_heavy":      (b"\x00" * 1000 + b"data") * 200,
    }
    return cases
def write_corpus(dirname):
    os.makedirs(dirname, exist_ok=True)
    for name, data in corpus().items():
        ext = ".txt" if name.startswith(("ascii", "utf8")) else ".bin"
        with open(os.path.join(dirname, name + ext), "wb") as f:
            f.write(data)
    print(f"wrote {len(corpus())} cases to {dirname}/")
# ───────────────────────── verification matrix ──────────────────────────
DEFAULT_ALPHABETS = ["auto", "byte", "utf8"]
DEFAULT_HWIDTHS   = [0, 1, 4, 8, 11, 13]
DEFAULT_METHODS   = ["lut", "bitwise", "canon"]
DEFAULT_LIMITS    = [15, 12, 0]          # 0 => no limiting (24)
def verify_matrix(workdir, cases, alphabets=None, hwidths=None,
                  methods=None, limits=None, binary="release"):
    """Encode → decode (every decoder) → external `diff`.
       Also cross-diffs the three decoders against each other: three
       structurally different implementations agreeing is much stronger
       evidence than a single round trip."""
    alphabets = alphabets or DEFAULT_ALPHABETS
    hwidths   = hwidths   or DEFAULT_HWIDTHS
    methods   = methods   or DEFAULT_METHODS
    limits    = limits    or DEFAULT_LIMITS
    bin_ = BINS[binary]
    os.makedirs(workdir, exist_ok=True)
    rows, fails = [], 0
    for case_name, path in cases.items():
        for alpha in alphabets:
            for lim in limits:
                huf = os.path.join(workdir, f"{case_name}.{alpha}.{lim}.huf")
                enc = run([bin_, "encode", path, huf,
                           "--alphabet", alpha, "--limit", str(lim)])
                if enc["rc"]:
                    rows.append(dict(case=case_name, alphabet=alpha, limit=lim,
                                     hwidth="-", method="encode", ok=False,
                                     detail=enc["stderr"].strip()[:400]))
                    fails += 1
                    continue
                outs = {}
                for hw in hwidths:
                    for m in methods:
                        if m != "lut" and hw not in (0,):   # hw only affects the LUT
                            continue
                        dec_out = os.path.join(workdir, f"{case_name}.{alpha}.{lim}.{hw}.{m}")
                        dec = run([bin_, "decode", huf, dec_out,
                                   "--method", m, "--hwidth", str(hw)])
                        d = diff_files(path, dec_out)
                        ok = (dec["rc"] == 0) and d["identical"]
                        fails += (not ok)
                        outs[(hw, m)] = dec_out
                        rows.append(dict(
                            case=case_name, alphabet=alpha, limit=lim,
                            hwidth=hw, method=m, ok=ok,
                            orig=d["size_a"], comp=size(huf), dec=d["size_b"],
                            ratio=round(size(huf) / d["size_a"], 4) if d["size_a"] else 0,
                            enc_ms=round(enc["sec"] * 1e3, 2),
                            dec_ms=round(dec["sec"] * 1e3, 2),
                            detail="" if ok else json.dumps(
                                {"rc": dec["rc"], "stderr": dec["stderr"][:300], "diff": d})))
                # cross-diff the decoders
                keys = sorted(outs)
                for i in range(1, len(keys)):
                    d = diff_files(outs[keys[0]], outs[keys[i]])
                    if not d["identical"]:
                        fails += 1
                        rows.append(dict(case=case_name, alphabet=alpha, limit=lim,
                                         hwidth=f"{keys[0]}~{keys[i]}", method="cross",
                                         ok=False, detail=json.dumps(d)))
    return {"rows": rows, "total": len(rows), "failures": fails,
            "passed": len(rows) - fails}
# ───────────────────────── report parsers ───────────────────────────────
_NUM = re.compile(r"^-?\d+$")
def parse_cg_file(path):
    """Parse a raw cachegrind/callgrind output file.
       Far more stable across valgrind versions than scraping cg_annotate."""
    events, fns, summary, totals = [], {}, None, None
    names = {"fl": {}, "fn": {}}
    fl = fn = None
    skip_next_cost = False
    try:
        fh = open(path, errors="replace")
    except OSError:
        return {"events": [], "summary": {}, "functions": []}
    with fh:
        for line in fh:
            line = line.rstrip("\n")
            if not line:
                continue
            if line.startswith("events:"):
                events = line.split(":", 1)[1].split(); continue
            if line.startswith("summary:"):
                summary = [int(x) for x in line.split(":", 1)[1].split()]; continue
            if line.startswith("totals:"):
                totals = [int(x) for x in line.split(":", 1)[1].split()]; continue
            if line.startswith("calls="):
                skip_next_cost = True; continue            # next cost line = inclusive
            m = re.match(r"^(fl|fi|fe|fn)=(?:\((\d+)\))?\s*(.*)$", line)
            if m:
                kind, num, name = m.groups()
                tgt = "fl" if kind in ("fl", "fi", "fe") else "fn"
                if num:
                    if name:
                        names[tgt][num] = name
                    name = names[tgt].get(num, name or "?")
                if tgt == "fl": fl = name
                else:           fn = name
                continue
            if re.match(r"^(ob|cob|cfi|cfn|jump|jcnd|desc|cmd|part|positions|"
                        r"version|creator|pid|thread|event|fl|fn)[:=]", line):
                continue
            parts = line.split()
            if len(parts) < 2:
                continue
            try:
                costs = [int(x) for x in parts[1:]]
            except ValueError:
                continue
            if skip_next_cost:
                skip_next_cost = False
                continue
            if fn is None:
                continue
            rec = fns.setdefault((fl or "?", fn), [0] * max(len(events), len(costs)))
            for i, c in enumerate(costs):
                if i < len(rec):
                    rec[i] += c
    if summary is None and totals is not None:
        summary = totals
    summary = summary or []
    sdict = {e: (summary[i] if i < len(summary) else 0) for i, e in enumerate(events)}
    funcs = []
    for (f, n), costs in fns.items():
        row = {"file": os.path.basename(f), "fn": n}
        row.update({e: (costs[i] if i < len(costs) else 0) for i, e in enumerate(events)})
        funcs.append(row)
    key = "Ir" if "Ir" in sdict else (events[0] if events else None)
    if key:
        funcs.sort(key=lambda r: -r.get(key, 0))
    return {"events": events, "summary": sdict, "functions": funcs[:80],
            "derived": cg_derived(sdict)}
def _pct(a, b): return round(100.0 * a / b, 4) if b else 0.0
def cg_derived(s):
    Ir  = s.get("Ir", 0)
    Dr, Dw = s.get("Dr", 0), s.get("Dw", 0)
    D   = Dr + Dw
    l1m = s.get("I1mr", 0) + s.get("D1mr", 0) + s.get("D1mw", 0)
    llm = s.get("ILmr", 0) + s.get("DLmr", 0) + s.get("DLmw", 0)
    Bc, Bcm = s.get("Bc", 0), s.get("Bcm", 0)
    Bi, Bim = s.get("Bi", 0), s.get("Bim", 0)
    return {
        "Ir": Ir, "D_refs": D,
        "I1_miss_pct":  _pct(s.get("I1mr", 0), Ir),
        "LLi_miss_pct": _pct(s.get("ILmr", 0), Ir),
        "D1_miss_pct":  _pct(s.get("D1mr", 0) + s.get("D1mw", 0), D),
        "LLd_miss_pct": _pct(s.get("DLmr", 0) + s.get("DLmw", 0), D),
        "LL_miss_pct":  _pct(llm, Ir + D),
        "branches": Bc + Bi,
        "mispredict_pct": _pct(Bcm + Bim, Bc + Bi),
        # cachegrind's own rule of thumb
        "est_cycles": Ir + 10 * l1m + 100 * llm,
    }
def parse_gprof(text):
    flat, lines = [], text.splitlines()
    start = None
    for i, l in enumerate(lines):
        if re.match(r"\s*%\s+cumulative", l):
            start = i + 2
            break
    if start is not None:
        for l in lines[start:]:
            if not l.strip():
                break
            m = re.match(r"\s*([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+"
                         r"(\d+)?\s*([\d.]+)?\s*([\d.]+)?\s+(\S.*)$", l)
            if m:
                g = m.groups()
                flat.append({"pct": float(g[0]), "cumulative_s": float(g[1]),
                             "self_s": float(g[2]),
                             "calls": int(g[3]) if g[3] else None,
                             "self_ms_call": float(g[4]) if g[4] else None,
                             "total_ms_call": float(g[5]) if g[5] else None,
                             "fn": g[6].strip()})
    total = sum(r["self_s"] for r in flat)
    note = ("no samples collected — increase --reps or use a larger input"
            if total == 0 else "")
    return {"flat": flat, "total_self_s": round(total, 6), "note": note}
def parse_massif(path):
    snaps, cur = [], {}
    try:
        fh = open(path, errors="replace")
    except OSError:
        return {"snapshots": [], "peak": {}}
    with fh:
        for line in fh:
            line = line.strip()
            if line.startswith("snapshot="):
                if cur: snaps.append(cur)
                cur = {"snapshot": int(line.split("=")[1])}
            for k in ("mem_heap_B", "mem_heap_extra_B", "mem_stacks_B", "time"):
                if line.startswith(k + "="):
                    cur[k] = int(line.split("=")[1])
    if cur: snaps.append(cur)
    peak = max(snaps, key=lambda s: s.get("mem_heap_B", 0) + s.get("mem_heap_extra_B", 0),
               default={})
    return {"snapshots": snaps, "peak": peak,
            "peak_heap_B": peak.get("mem_heap_B", 0) + peak.get("mem_heap_extra_B", 0)}
def parse_memcheck(text):
    def grab(pat, cast=int, default=0):
        m = re.search(pat, text)
        return cast(m.group(1).replace(",", "")) if m else default
    return {
        "errors":          grab(r"ERROR SUMMARY: ([\d,]+) errors"),
        "contexts":        grab(r"ERROR SUMMARY: [\d,]+ errors from ([\d,]+) contexts"),
        "definitely_lost": grab(r"definitely lost: ([\d,]+) bytes"),
        "indirectly_lost": grab(r"indirectly lost: ([\d,]+) bytes"),
        "possibly_lost":   grab(r"possibly lost: ([\d,]+) bytes"),
        "still_reachable": grab(r"still reachable: ([\d,]+) bytes"),
        "allocs":          grab(r"total heap usage: ([\d,]+) allocs"),
        "frees":           grab(r"total heap usage: [\d,]+ allocs, ([\d,]+) frees"),
        "bytes_allocated": grab(r"allocs, [\d,]+ frees, ([\d,]+) bytes allocated"),
    }
# ───────────────────────── profiling drivers ────────────────────────────
def _workload(binpath, op, infile, rundir, reps, hwidth, alphabet, limit, method):
    if op == "bench":
        return [binpath, "bench", infile, "--reps", str(reps),
                "--hwidth", str(hwidth), "--alphabet", alphabet, "--limit", str(limit)]
    if op == "encode":
        return [binpath, "encode", infile, os.path.join(rundir, "w.huf"),
                "--alphabet", alphabet, "--limit", str(limit)]
    huf = os.path.join(rundir, "w.huf")
    if not os.path.exists(huf):
        run([BINS["release"], "encode", infile, huf, "--alphabet", alphabet,
             "--limit", str(limit)])
    return [binpath, "decode", huf, os.path.join(rundir, "w.out"),
            "--method", method, "--hwidth", str(hwidth)]
def profile(tool, rundir, infile, op="bench", reps=5, hwidth=0,
            alphabet="auto", limit=15, method="lut",
            cache=None, branch_sim=True):
    os.makedirs(rundir, exist_ok=True)
    art, parsed = {}, {}
    if tool == "gprof":
        if not os.path.exists(BINS["pg"]):
            return {"error": "huffman-pg missing — run `make profile`"}
        cmd = _workload(os.path.abspath(BINS["pg"]), op, os.path.abspath(infile),
                        rundir, reps, hwidth, alphabet, limit, method)
        r = run(cmd, cwd=rundir)                       # gmon.out lands in rundir
        g = run(["gprof", "-b", os.path.abspath(BINS["pg"]),
                 os.path.join(rundir, "gmon.out")])
        open(os.path.join(rundir, "gprof.txt"), "w").write(g["stdout"] + g["stderr"])
        art["gprof.txt"] = "gprof.txt"
        art["gmon.out"] = "gmon.out"
        parsed = parse_gprof(g["stdout"])
        parsed["raw"] = g["stdout"][:200_000]
        return {"run": r, "parsed": parsed, "artifacts": art, "kind": "gprof"}
    if not have("valgrind"):
        return {"error": "valgrind not installed"}
    if not os.path.exists(BINS["dbg"]):
        return {"error": "huffman-dbg missing — run `make dbg`"}
    binp = os.path.abspath(BINS["dbg"])
    cmd = _workload(binp, op, os.path.abspath(infile), rundir, max(1, reps // 5),
                    hwidth, alphabet, limit, method)
    if tool in ("cachegrind", "callgrind"):
        outf = os.path.join(rundir, f"{tool}.out")
        vg = ["valgrind", f"--tool={tool}"]
        if tool == "cachegrind":
            vg += ["--cache-sim=yes", f"--branch-sim={'yes' if branch_sim else 'no'}",
                   f"--cachegrind-out-file={outf}"]
            if cache:
                for k in ("I1", "D1", "LL"):
                    if cache.get(k): vg.append(f"--{k}={cache[k]}")
        else:
            vg += [f"--callgrind-out-file={outf}"]
        r = run(vg + cmd, cwd=rundir)
        parsed = parse_cg_file(outf)
        ann = "cg_annotate" if tool == "cachegrind" else "callgrind_annotate"
        if have(ann):
            a = run([ann, outf])
            open(os.path.join(rundir, f"{tool}.txt"), "w").write(a["stdout"])
            art[f"{tool}.txt"] = f"{tool}.txt"
            parsed["raw"] = a["stdout"][:200_000]
        art[f"{tool}.out"] = f"{tool}.out"
        return {"run": r, "parsed": parsed, "artifacts": art, "kind": tool}
    if tool == "massif":
        outf = os.path.join(rundir, "massif.out")
        r = run(["valgrind", "--tool=massif", f"--massif-out-file={outf}"] + cmd, cwd=rundir)
        parsed = parse_massif(outf)
        if have("ms_print"):
            a = run(["ms_print", outf])
            open(os.path.join(rundir, "massif.txt"), "w").write(a["stdout"])
            art["massif.txt"] = "massif.txt"
            parsed["raw"] = a["stdout"][:200_000]
        art["massif.out"] = "massif.out"
        return {"run": r, "parsed": parsed, "artifacts": art, "kind": "massif"}
    if tool == "memcheck":
        r = run(["valgrind", "--tool=memcheck", "--leak-check=full",
                 "--show-leak-kinds=all", "--track-origins=yes",
                 "--error-exitcode=0"] + cmd, cwd=rundir)
        open(os.path.join(rundir, "memcheck.txt"), "w").write(r["stderr"])
        parsed = parse_memcheck(r["stderr"])
        parsed["raw"] = r["stderr"][:200_000]
        return {"run": r, "parsed": parsed, "artifacts": {"memcheck.txt": "memcheck.txt"},
                "kind": "memcheck"}
    return {"error": f"unknown tool: {tool}"}
# ───────────────────────── CLI (for `make verify` / `make corpus`) ──────
if __name__ == "__main__":
    import argparse, tempfile
    ap = argparse.ArgumentParser()
    ap.add_argument("--write-corpus", metavar="DIR")
    ap.add_argument("--verify", action="store_true")
    a = ap.parse_args()
    if a.write_corpus:
        write_corpus(a.write_corpus); sys.exit(0)
    if a.verify:
        d = tempfile.mkdtemp(prefix="huff_verify_")
        cdir = os.path.join(d, "corpus"); write_corpus(cdir)
        cases = {n: os.path.join(cdir, f) for f in sorted(os.listdir(cdir))
                 for n in [os.path.splitext(f)[0]]}
        res = verify_matrix(os.path.join(d, "work"), cases)
        for r in res["rows"]:
            if not r["ok"]:
                print("FAIL", r)
        print(f"\n{res['passed']}/{res['total']} passed, {res['failures']} failures")
        sys.exit(1 if res["failures"] else 0)
    ap.print_help()