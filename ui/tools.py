#!/usr/bin/env python3
"""Subprocess plumbing, the external diff harness, the tiered verification
   matrix, and tolerant parsers for cachegrind/callgrind/massif/gprof/memcheck.
   Nothing here lives inside the C coder on purpose: the coder always writes
   its output and correctness is established externally, by diffing in/<rel>
   against out/dec/<rel>."""
from __future__ import annotations
import concurrent.futures as cf
import hashlib, os, re, shutil, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import paths
BINS = {"release": os.path.join(paths.ROOT, "huffman"),
        "pg":      os.path.join(paths.ROOT, "huffman-pg"),
        "dbg":     os.path.join(paths.ROOT, "huffman-dbg")}
VIZ  = os.path.join(paths.ROOT, "viz", "visualize.py")
TOOLS = ("valgrind", "cg_annotate", "callgrind_annotate", "ms_print",
         "gprof", "diff", "cmp", "dot")
# main.c exit codes
EXIT = {0: "ok", 1: "usage", 2: "io", 3: "mem", 4: "format",
        5: "arg", 6: "alphabet-overflow"}
EXIT_ALPHA = 6
def have(t): return shutil.which(t) is not None
def env_report():
    return {"binaries": {k: os.path.exists(v) for k, v in BINS.items()},
            "tools": {t: have(t) for t in TOOLS},
            "categories": list(paths.CATEGORIES) + [paths.CUSTOM],
            "dirs": {"in": paths.IN_DIR, "enc": paths.ENC_DIR,
                     "dec": paths.DEC_DIR, "reports": paths.REPORTS},
            "hint": "make tools corpus   # build + generate in/"}
def run(cmd, cwd=None, timeout=3600):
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
    try:
        with open(path, "rb") as f:
            for b in iter(lambda: f.read(1 << 20), b""):
                h.update(b)
    except OSError:
        return ""
    return h.hexdigest()
# ───────────────────────── the diff harness ─────────────────────────────
def _hex_window(path, off, n=16):
    try:
        with open(path, "rb") as f:
            f.seek(max(0, off - n // 2))
            return f.read(n).hex(" ")
    except OSError:
        return ""
def diff_files(a, b):
    """Run the real `diff`, then `cmp` for the first differing offset."""
    res = {"a": a, "b": b, "size_a": paths.size(a), "size_b": paths.size(b),
           "sha_a": sha256(a), "sha_b": sha256(b)}
    if have("diff"):
        r = run(["diff", "-q", "--", a, b])
        res.update(tool="diff", rc=r["rc"], identical=(r["rc"] == 0),
                   message=(r["stdout"] + r["stderr"]).strip())
    else:
        import filecmp
        ident = filecmp.cmp(a, b, shallow=False)
        res.update(tool="filecmp", rc=0 if ident else 1, identical=ident, message="")
    if not res["identical"] and have("cmp"):
        c = run(["cmp", "--", a, b])
        res["cmp"] = (c["stdout"] + c["stderr"]).strip()
        m = re.search(r"byte (\d+)", res["cmp"])
        if m:
            off = int(m.group(1)) - 1
            res["first_diff_offset"] = off
            res["hex_a"] = _hex_window(a, off)
            res["hex_b"] = _hex_window(b, off)
    return res
# ───────────────────────── tiered verification plan ─────────────────────
#  Default config LAST in every list, so out/enc and out/dec are left
#  holding the default-config artefacts when the sweep finishes.
TIERS = {
    "full":   dict(max_bytes=1 << 20,
                   alphabets=["byte", "utf8", "auto"], limits=[12, 0, 15],
                   hwidths=[1, 4, 8, 11, 13, 0], methods=["bitwise", "canon", "lut"]),
    "medium": dict(max_bytes=64 << 20,
                   alphabets=["byte", "utf8", "auto"], limits=[12, 15],
                   hwidths=[11, 0], methods=["canon", "lut"]),
    "smoke":  dict(max_bytes=None,
                   alphabets=["auto"], limits=[15],
                   hwidths=[0], methods=["lut"]),
}
DETERMINISM_MAX = 8 << 20
def tier_for(size, forced=None):
    if forced in TIERS:
        return forced
    for name in ("full", "medium"):
        mb = TIERS[name]["max_bytes"]
        if mb is not None and size <= mb:
            return name
    return "smoke"
def _chosen_alphabet(stderr):
    m = re.search(r"^alphabet\s*:\s*(\S+)", stderr, re.M)
    return m.group(1) if m else "?"
def _verify_one(rel, binary="release", forced_tier=None):
    """Encode -> decode (every decoder) -> external diff, for one input.
       Reuses the canonical out/enc + out/dec paths and diffs immediately,
       so disk use stays at ~2x the corpus no matter how wide the sweep."""
    bin_  = BINS[binary]
    src   = paths.in_path(rel)
    huf   = paths.enc_path(rel)
    dec   = paths.dec_path(rel)
    paths.ensure_parent(huf); paths.ensure_parent(dec)
    nb    = paths.size(src)
    tier  = tier_for(nb, forced_tier)
    cfg   = TIERS[tier]
    cat   = paths.category_of(rel)
    rows  = []
    def row(**kw):
        base = dict(case=rel, category=cat, tier=tier, alphabet="", limit="",
                    hwidth="", method="", status="FAIL", ok=False, orig=nb,
                    comp=None, dec=None, ratio=None, chose="", enc_ms=None,
                    dec_ms=None, note="", detail="")
        base.update(kw); rows.append(base); return base
    # encoder determinism: same input + same config => bit-identical .huf
    determinism = None
    if nb <= DETERMINISM_MAX:
        a = run([bin_, "encode", src, huf, "--alphabet", "auto", "--limit", "15"])
        s1 = sha256(huf) if a["rc"] == 0 else ""
        b = run([bin_, "encode", src, huf, "--alphabet", "auto", "--limit", "15"])
        s2 = sha256(huf) if b["rc"] == 0 else ""
        determinism = bool(s1) and (s1 == s2)
        if not determinism:
            row(alphabet="auto", limit=15, method="determinism",
                note="encoder is NOT deterministic", detail=f"{s1[:16]} != {s2[:16]}")
    for alpha in cfg["alphabets"]:
        for lim in cfg["limits"]:
            enc = run([bin_, "encode", src, huf, "--alphabet", alpha,
                       "--limit", str(lim), "--verbose"])
            if enc["rc"] != 0:
                # `--alphabet utf8` on an input with more distinct code points
                # than HUFF_MAX_SYMBOLS *must* fail.  That is the design, not
                # a bug: classify it as expected, not as a regression.
                expected = (alpha == "utf8" and enc["rc"] == EXIT_ALPHA)
                row(alphabet=alpha, limit=lim, method="encode",
                    status="XFAIL" if expected else "FAIL", ok=expected,
                    note=("expected: " if expected else "") +
                         EXIT.get(enc["rc"], f"exit {enc['rc']}"),
                    detail=enc["stderr"].strip()[:400])
                continue
            chose, comp = _chosen_alphabet(enc["stderr"]), paths.size(huf)
            shas = {}
            for hw in cfg["hwidths"]:
                for m in cfg["methods"]:
                    if m != "lut" and hw != 0:      # hwidth only affects the LUT
                        continue
                    d = run([bin_, "decode", huf, dec, "--method", m,
                             "--hwidth", str(hw)])
                    df = diff_files(src, dec)
                    ok = (d["rc"] == 0) and df["identical"]
                    shas[(hw, m)] = df["sha_b"]
                    r = row(alphabet=alpha, limit=lim, hwidth=hw, method=m,
                            status="PASS" if ok else "FAIL", ok=ok,
                            comp=comp, dec=df["size_b"], chose=chose,
                            ratio=round(comp / nb, 4) if nb else None,
                            enc_ms=round(enc["sec"] * 1e3, 2),
                            dec_ms=round(d["sec"] * 1e3, 2))
                    if not ok:
                        r["detail"] = str({"rc": d["rc"],
                                           "exit": EXIT.get(d["rc"], d["rc"]),
                                           "stderr": d["stderr"][:200],
                                           "diff": {k: df.get(k) for k in
                                                    ("size_a", "size_b", "sha_a", "sha_b",
                                                     "first_diff_offset", "hex_a", "hex_b")}})
                    if determinism is False:
                        r["note"] = "non-deterministic encoder"
            # cross-decoder agreement, via hashes — no extra files on disk
            uniq = set(shas.values())
            if len(uniq) > 1:
                row(alphabet=alpha, limit=lim, method="cross",
                    note="decoders disagree with each other",
                    detail=str({f"{k[1]}@hw{k[0]}": v[:16] for k, v in shas.items()}))
    return rows
def verify(rels, binary="release", forced_tier=None, workers=None):
    """Inputs are verified in parallel across files (each file owns its own
       out/enc + out/dec paths, so there is no collision); configs for a
       given file run sequentially because they share those paths."""
    rels = list(rels)
    workers = workers or min(4, (os.cpu_count() or 2))
    rows = []
    with cf.ThreadPoolExecutor(max_workers=max(1, workers)) as ex:
        for r in ex.map(lambda x: _verify_one(x, binary, forced_tier), rels):
            rows.extend(r)
    fails = sum(1 for r in rows if not r["ok"])
    xf    = sum(1 for r in rows if r["status"] == "XFAIL")
    return {"rows": rows, "total": len(rows), "failures": fails,
            "xfail": xf, "passed": len(rows) - fails - xf}
# ───────────────────────── report parsers (unchanged) ───────────────────
def parse_cg_file(path):
    events, fns, summary, totals = [], {}, None, None
    names = {"fl": {}, "fn": {}}
    fl = fn = None
    skip_next_cost = False
    try:
        fh = open(path, errors="replace")
    except OSError:
        return {"events": [], "summary": {}, "functions": [], "derived": {}}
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
                skip_next_cost = True; continue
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
                        r"version|creator|pid|thread|event)[:=]", line):
                continue
            parts = line.split()
            if len(parts) < 2:
                continue
            try:
                costs = [int(x) for x in parts[1:]]
            except ValueError:
                continue
            if skip_next_cost:
                skip_next_cost = False; continue
            if fn is None:
                continue
            rec = fns.setdefault((fl or "?", fn), [0] * max(len(events), len(costs)))
            for i, c in enumerate(costs):
                if i < len(rec):
                    rec[i] += c
    if summary is None:
        summary = totals or []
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
    Ir = s.get("Ir", 0); Dr, Dw = s.get("Dr", 0), s.get("Dw", 0); D = Dr + Dw
    l1m = s.get("I1mr", 0) + s.get("D1mr", 0) + s.get("D1mw", 0)
    llm = s.get("ILmr", 0) + s.get("DLmr", 0) + s.get("DLmw", 0)
    Bc, Bcm, Bi, Bim = (s.get("Bc", 0), s.get("Bcm", 0), s.get("Bi", 0), s.get("Bim", 0))
    return {"Ir": Ir, "D_refs": D,
            "I1_miss_pct":  _pct(s.get("I1mr", 0), Ir),
            "LLi_miss_pct": _pct(s.get("ILmr", 0), Ir),
            "D1_miss_pct":  _pct(s.get("D1mr", 0) + s.get("D1mw", 0), D),
            "LLd_miss_pct": _pct(s.get("DLmr", 0) + s.get("DLmw", 0), D),
            "LL_miss_pct":  _pct(llm, Ir + D),
            "branches": Bc + Bi, "mispredict_pct": _pct(Bcm + Bim, Bc + Bi),
            "est_cycles": Ir + 10 * l1m + 100 * llm}
def parse_gprof(text):
    flat, lines, start = [], text.splitlines(), None
    for i, l in enumerate(lines):
        if re.match(r"\s*%\s+cumulative", l):
            start = i + 2; break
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
    return {"flat": flat, "total_self_s": round(total, 6),
            "note": "no samples collected — increase --reps or use a larger input"
                    if total == 0 else ""}
def parse_massif(path):
    snaps, cur = [], {}
    try:
        fh = open(path, errors="replace")
    except OSError:
        return {"snapshots": [], "peak": {}, "peak_heap_B": 0}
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
    def grab(pat):
        m = re.search(pat, text)
        return int(m.group(1).replace(",", "")) if m else 0
    return {"errors": grab(r"ERROR SUMMARY: ([\d,]+) errors"),
            "contexts": grab(r"ERROR SUMMARY: [\d,]+ errors from ([\d,]+) contexts"),
            "definitely_lost": grab(r"definitely lost: ([\d,]+) bytes"),
            "indirectly_lost": grab(r"indirectly lost: ([\d,]+) bytes"),
            "possibly_lost": grab(r"possibly lost: ([\d,]+) bytes"),
            "still_reachable": grab(r"still reachable: ([\d,]+) bytes"),
            "allocs": grab(r"total heap usage: ([\d,]+) allocs"),
            "frees": grab(r"total heap usage: [\d,]+ allocs, ([\d,]+) frees"),
            "bytes_allocated": grab(r"allocs, [\d,]+ frees, ([\d,]+) bytes allocated")}
# ───────────────────────── profiling drivers ────────────────────────────
def _workload(binpath, op, rel, reps, hwidth, alphabet, limit, method):
    src = paths.in_path(rel); huf = paths.enc_path(rel); dec = paths.dec_path(rel)
    paths.ensure_parent(huf); paths.ensure_parent(dec)
    if op == "bench":
        return [binpath, "bench", src, "--reps", str(reps), "--hwidth", str(hwidth),
                "--alphabet", alphabet, "--limit", str(limit)]
    if op == "encode":
        return [binpath, "encode", src, huf, "--alphabet", alphabet, "--limit", str(limit)]
    if not os.path.exists(huf):
        run([BINS["release"], "encode", src, huf, "--alphabet", alphabet,
             "--limit", str(limit)])
    return [binpath, "decode", huf, dec, "--method", method, "--hwidth", str(hwidth)]
def profile(tool, run_id, rel, op="bench", reps=5, hwidth=0, alphabet="auto",
            limit=15, method="lut", cache=None, branch_sim=True):
    rundir = paths.report_dir(run_id)           # artefacts never go under out/
    art = {}
    if tool == "gprof":
        if not os.path.exists(BINS["pg"]):
            return {"error": "huffman-pg missing — run `make profile`"}
        cmd = _workload(os.path.abspath(BINS["pg"]), op, rel, reps, hwidth,
                        alphabet, limit, method)
        r = run(cmd, cwd=rundir)                # gmon.out lands in rundir
        g = run(["gprof", "-b", os.path.abspath(BINS["pg"]),
                 os.path.join(rundir, "gmon.out")])
        open(os.path.join(rundir, "gprof.txt"), "w").write(g["stdout"] + g["stderr"])
        art = {"gprof.txt": "gprof.txt", "gmon.out": "gmon.out"}
        p = parse_gprof(g["stdout"]); p["raw"] = g["stdout"][:200_000]
        return {"run": r, "parsed": p, "artifacts": art, "kind": "gprof"}
    if not have("valgrind"):
        return {"error": "valgrind not installed"}
    if not os.path.exists(BINS["dbg"]):
        return {"error": "huffman-dbg missing — run `make dbg`"}
    binp = os.path.abspath(BINS["dbg"])
    cmd = _workload(binp, op, rel, max(1, reps // 5), hwidth, alphabet, limit, method)
    if tool in ("cachegrind", "callgrind"):
        outf = os.path.join(rundir, f"{tool}.out")
        vg = ["valgrind", f"--tool={tool}"]
        if tool == "cachegrind":
            vg += ["--cache-sim=yes", f"--branch-sim={'yes' if branch_sim else 'no'}",
                   f"--cachegrind-out-file={outf}"]
            for k in ("I1", "D1", "LL"):
                if cache and cache.get(k):
                    vg.append(f"--{k}={cache[k]}")
        else:
            vg += [f"--callgrind-out-file={outf}"]
        r = run(vg + cmd, cwd=rundir)
        p = parse_cg_file(outf)
        ann = "cg_annotate" if tool == "cachegrind" else "callgrind_annotate"
        if have(ann):
            a = run([ann, outf])
            open(os.path.join(rundir, f"{tool}.txt"), "w").write(a["stdout"])
            art[f"{tool}.txt"] = f"{tool}.txt"
            p["raw"] = a["stdout"][:200_000]
        art[f"{tool}.out"] = f"{tool}.out"
        return {"run": r, "parsed": p, "artifacts": art, "kind": tool}
    if tool == "massif":
        outf = os.path.join(rundir, "massif.out")
        r = run(["valgrind", "--tool=massif", f"--massif-out-file={outf}"] + cmd, cwd=rundir)
        p = parse_massif(outf)
        if have("ms_print"):
            a = run(["ms_print", outf])
            open(os.path.join(rundir, "massif.txt"), "w").write(a["stdout"])
            art["massif.txt"] = "massif.txt"; p["raw"] = a["stdout"][:200_000]
        art["massif.out"] = "massif.out"
        return {"run": r, "parsed": p, "artifacts": art, "kind": "massif"}
    if tool == "memcheck":
        r = run(["valgrind", "--tool=memcheck", "--leak-check=full",
                 "--show-leak-kinds=all", "--track-origins=yes",
                 "--error-exitcode=0"] + cmd, cwd=rundir)
        open(os.path.join(rundir, "memcheck.txt"), "w").write(r["stderr"])
        p = parse_memcheck(r["stderr"]); p["raw"] = r["stderr"][:200_000]
        return {"run": r, "parsed": p, "artifacts": {"memcheck.txt": "memcheck.txt"},
                "kind": "memcheck"}
    return {"error": f"unknown tool: {tool}"}
# ───────────────────────── CLI (make verify) ────────────────────────────
if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--verify", action="store_true")
    ap.add_argument("--tier", choices=list(TIERS))
    ap.add_argument("--only", metavar="CATEGORY")
    ap.add_argument("--workers", type=int, default=0)
    a = ap.parse_args()
    if not a.verify:
        ap.print_help(); sys.exit(0)
    rels = [r["rel"] for r in paths.list_inputs()
            if not a.only or r["category"] == a.only]
    if not rels:
        print("in/ is empty — run `make corpus`"); sys.exit(1)
    print(f"verifying {len(rels)} inputs from in/ …")
    res = verify(rels, forced_tier=a.tier, workers=a.workers or None)
    for r in res["rows"]:
        if r["status"] == "FAIL":
            print("FAIL", {k: r[k] for k in ("case", "alphabet", "limit", "hwidth",
                                             "method", "note")})
            if r["detail"]:
                print("     ", r["detail"][:300])
        elif r["status"] == "XFAIL":
            print("xfail", r["case"], r["alphabet"], "-", r["note"])
    print(f"\n{res['passed']} passed, {res['xfail']} expected-fail, "
          f"{res['failures']} FAILED, {res['total']} total")
    sys.exit(1 if res["failures"] else 0)