#!/usr/bin/env python3
"""Huffman visualiser for the v2 JSON dump.
  ./huffman dump out.huf --json codes.json
  python viz/visualize.py codes.json -o viz_out/ --hwidth 4
Emits huffman_tree.dot/.png and huffman_tables.html.  The primary LUT is
run-length collapsed, so an 8192-entry table renders as ~100 rows.
"""
import argparse, json, os, subprocess, sys
# ─── tree ────────────────────────────────────────────────────────────────
def build_tree(symbols):
    nid = [0]
    def new(): n = {"id": nid[0], "ch": {}}; nid[0] += 1; return n
    root = new()
    for s in symbols:
        cur = root
        for bit in s["code"]:
            cur = cur["ch"].setdefault(bit, new())
        cur["sym"] = s
    return root
def tree_dot(root, title):
    out = ['digraph HuffmanTree {', '  rankdir=TB;',
           '  graph [bgcolor="transparent", fontcolor="#e4e4ef"];',
           '  node [fontname="DejaVu Sans Mono", fontsize=11, fontcolor="#12121c"];',
           '  edge [fontname="DejaVu Sans Mono", fontsize=10, color="#9aa0bf", fontcolor="#cfd6f5"];',
           f'  labelloc="t"; label="{dot_esc(title)}"; fontsize=14;']
    def walk(n, pid=None, el=None):
        i = n["id"]
        if "sym" in n:
            s = n["sym"]
            lab = dot_esc(f'{s["char"]}\\nU+{s["codepoint"]:04X} len={s["length"]}')
            out.append(f'  n{i} [label="{lab}", shape=box, style="filled,rounded", fillcolor="#A8D8EA"];')
        else:
            out.append(f'  n{i} [label="", shape=circle, width=.22, fixedsize=true, '
                       f'style=filled, fillcolor="#FFD700"];')
        if pid is not None:
            out.append(f'  n{pid} -> n{i} [label=" {el}"];')
        for b in sorted(n["ch"]):
            walk(n["ch"][b], i, b)
    walk(root)
    out.append('}')
    return "\n".join(out)
# ─── tables ──────────────────────────────────────────────────────────────
# ─── scoped, palette-matched CSS.  Every rule is under .hviz so that even
#     a direct innerHTML of this document cannot restyle a host page.
CSS = """html,body{margin:0;background:#1a1a2e}
.hviz{font:13px/1.5 'Segoe UI',system-ui,sans-serif;background:#1a1a2e;color:#e4e4ef;padding:14px}
.hviz h2{color:#e94560;margin:20px 0 6px;font-size:1.05em}
.hviz table{border-collapse:collapse;background:#16213e;margin:6px 0 18px;border:1px solid #23233a;
  font-family:'JetBrains Mono','Courier New',monospace;font-size:12px}
.hviz th{background:#0f3460;color:#fff;padding:6px 10px;text-align:left;position:sticky;top:0}
.hviz td{padding:4px 10px;border-bottom:1px solid #21213a;white-space:nowrap}
.hviz tr:hover td{background:#1b2442}
.hviz .ext{background:#3a3014}.hviz .slow{background:#3a1a20}
.hviz .badge{display:inline-block;padding:2px 8px;border-radius:9px;background:#0f3460;
  margin:0 6px 4px 0;font-size:12px}
.hviz code{color:#ffd93d}"""


def h_esc(s):
    return (str(s).replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;"))


def dot_esc(s):
    return str(s).replace("\\", "\\\\").replace('"', '\\"')

def bitrev(v, n):
    r = 0
    for _ in range(n): r = (r << 1) | (v & 1); v >>= 1
    return r

def tables_html(data, hwidth):
    syms = data["symbols"]
    if not syms:
        note = "stored block (no coding)" if data.get("stored") else "no symbols"
        return (f"<!DOCTYPE html><html><head><meta charset='utf-8'><style>{CSS}</style></head>"
                f"<body><div class='hviz'><h2>Nothing to show</h2><p>{note}</p></div></body></html>")
    maxlen = max(s["length"] for s in syms)
    hwidth = max(1, min(hwidth, maxlen))
    psz = 1 << hwidth
    codes = {s["index"]: (bitrev(int(s["code"], 2), s["length"]), s["length"], h_esc(s["char"]))
             for s in syms}
    primary, ext = [None] * psz, {}
    for ix, (c, ln, ch) in codes.items():
        if ln <= hwidth:
            for r in range(1 << (hwidth - ln)):
                primary[c | (r << ln)] = (ch, ln, "direct")
        else:
            ext.setdefault(c & (psz - 1), []).append((ix, c >> hwidth, ln - hwidth, ch))
    for p, entries in ext.items():
        w = max(r for _, _, r, _ in entries)
        repl = (1 << w) / len(entries)
        kind = "extension" if (1 << w) <= 256 and repl <= 8 else "slow (shared fallback)"
        primary[p] = (f"&rarr; {kind} [{p}]", hwidth, "extension" if "ext" in kind else "slow")
    L = data.get("lut", {})
    h = [f"<!DOCTYPE html><html><head><meta charset='utf-8'><title>Huffman tables</title>"
         f"<style>{CSS}</style></head><body><div class='hviz'>",
         "<h2>Summary</h2><p>",
         f"<span class='badge'>alphabet: {h_esc(data.get('alphabet'))}</span>",
         f"<span class='badge'>strategy: {h_esc(data.get('strategy'))}</span>",
         f"<span class='badge'>hw: {data.get('hwidth')}</span>",
         f"<span class='badge'>max len: {data.get('max_len')}</span>",
         f"<span class='badge'>symbols: {data.get('num_symbols')}</span>",
         f"<span class='badge'>LUT: {L.get('bytes',0)} B "
         f"({L.get('ext_tables',0)} sub-tables / {L.get('ext_entries',0)} entries, "
         f"{L.get('slow_prefixes',0)} slow)</span>",
         f"<span class='badge'>P(ext)={100*L.get('p_ext',0):.3f}% "
         f"P(slow)={100*L.get('p_slow',0):.3f}%</span></p>"]
    h.append("<h2>Symbol code table</h2><table><tr><th>#</th><th>code point</th><th>char</th>"
             "<th>utf‑8</th><th>len</th><th>code (MSB)</th></tr>")
    for s in sorted(syms, key=lambda x: (x["length"], x["index"]))[:4096]:
        h.append(f"<tr><td>{s['index']}</td><td>U+{s['codepoint']:04X}</td>"
                 f"<td>{h_esc(s['char'])}</td>"
                 f"<td>{h_esc(s['utf8'])}</td><td>{s['length']}</td><td>{s['code']}</td></tr>")
    h.append("</table>")
    # run-length collapse the primary table
    h.append(f"<h2>Primary LUT (hw={hwidth}, {psz} entries — runs collapsed)</h2>")
    h.append("<table><tr><th>index range</th><th>bits (first)</th><th>symbol</th>"
             "<th>len</th><th>type</th></tr>")
    i = 0
    while i < psz:
        j = i
        while j + 1 < psz and primary[j + 1] == primary[i]:
            j += 1
        e = primary[i]
        rng = f"{i}" if i == j else f"{i}–{j} ({j-i+1}×)"
        if e:
            sym, ln, typ = e
            cls = f' class="{typ}"' if typ in ("extension", "slow") else ""
            h.append(f"<tr{cls}><td>{rng}</td><td>{i:0{hwidth}b}</td><td>{sym}</td>"
                     f"<td>{ln}</td><td>{typ}</td></tr>")
        else:
            h.append(f"<tr><td>{rng}</td><td>{i:0{hwidth}b}</td><td>—</td><td>—</td><td>unused</td></tr>")
        i = j + 1
    h.append("</table>")
    for p in sorted(ext):
        entries = ext[p]
        w = max(r for _, _, r, _ in entries)
        esz = 1 << w
        tbl = [None] * esz
        for _, rc, rl, ch in entries:
            for r in range(1 << (w - rl)):
                tbl[rc | (r << rl)] = (ch, rl)
        h.append(f"<h2>Sub-table prefix <code>{p:0{hwidth}b}</code> "
                 f"(w={w}, {esz} entries, {len(entries)} symbols, "
                 f"replication {esz/len(entries):.1f}×)</h2>")
        h.append("<table><tr><th>idx</th><th>bits</th><th>symbol</th><th>rem len</th></tr>")
        for k, e in enumerate(tbl):
            if e:
                h.append(f"<tr><td>{k}</td><td>{k:0{w}b}</td><td>{e[0]}</td><td>{e[1]}</td></tr>")
        h.append("</table>")
    h.append("</div></body></html>")
    return "\n".join(h)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input")
    ap.add_argument("-o", "--output-dir", default=".")
    ap.add_argument("--hwidth", type=int, default=4)
    ap.add_argument("--tree-max", type=int, default=128,
                    help="skip the DOT tree above this many symbols")
    ap.add_argument("--format", choices=["dot", "html", "all"], default="all")
    a = ap.parse_args()
    data = json.load(sys.stdin if a.input == "-" else open(a.input, encoding="utf-8"))
    os.makedirs(a.output_dir, exist_ok=True)
    syms = data["symbols"]
    if a.format in ("dot", "all"):
        if len(syms) > a.tree_max:
            print(f"(tree skipped: {len(syms)} symbols > --tree-max {a.tree_max})")
        else:
            dot = tree_dot(build_tree(syms), f"Huffman tree ({data.get('alphabet')})")
            dp = os.path.join(a.output_dir, "huffman_tree.dot")
            open(dp, "w", encoding="utf-8").write(dot)
            print("DOT  ->", dp)
            try:
                png = os.path.join(a.output_dir, "huffman_tree.png")
                subprocess.run(["dot", "-Tpng", dp, "-o", png], check=True, capture_output=True)
                print("PNG  ->", png)
            except (FileNotFoundError, subprocess.CalledProcessError):
                print("(install graphviz for PNG)")
    if a.format in ("html", "all"):
        hp = os.path.join(a.output_dir, "huffman_tables.html")
        open(hp, "w", encoding="utf-8").write(tables_html(data, a.hwidth))
        print("HTML ->", hp)
if __name__ == "__main__":
    main()