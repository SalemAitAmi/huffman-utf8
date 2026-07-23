#!/usr/bin/env python3
"""The in/ and out/ trees.  Every path in the project goes through here.
    in/<category>/<name>.<ext>     inputs   (category optional: custom files
                                   may live directly in in/)
    out/enc/<rel>.<ext>.huf        encoded  (original extension + .huf)
    out/dec/<rel>.<ext>            decoded  (original name + extension)
    reports/<run-id>/…             profiler artefacts — never under out/
`rel` is always the in/-relative path of the ORIGINAL input.  out/enc and
out/dec mirror in/ exactly, so rel is the key for everything.
Traversal guard: rel is normalised and both '..' and absolute paths are
rejected, so the lexical join cannot escape its root.  Symlinks *inside*
in/ are honoured on purpose — pointing in/multilingual/jawiki.xml at a
200 MB file on another disk is a legitimate thing to want.
"""
from __future__ import annotations
import os, re, shutil, unicodedata
ROOT     = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IN_DIR   = os.path.join(ROOT, "in")
OUT_DIR  = os.path.join(ROOT, "out")
ENC_DIR  = os.path.join(OUT_DIR, "enc")
DEC_DIR  = os.path.join(OUT_DIR, "dec")
REPORTS  = os.path.join(ROOT, "reports")
CATEGORIES = ("trivial", "high-redundancy", "low-redundancy",
              "multilingual", "structured", "worst-case")
CUSTOM  = "custom"          # label for files sitting directly in in/
HUF_EXT = ".huf"
class PathError(ValueError):
    pass
def ensure_tree():
    for c in CATEGORIES:
        os.makedirs(os.path.join(IN_DIR, c), exist_ok=True)
    for d in (ENC_DIR, DEC_DIR, REPORTS):
        os.makedirs(d, exist_ok=True)
def norm_rel(rel):
    if rel is None:
        raise PathError("missing path")
    r = str(rel).replace("\\", "/").strip()
    if not r:
        raise PathError("empty path")
    if r.startswith("/") or re.match(r"^[A-Za-z]:", r):
        raise PathError(f"absolute path rejected: {rel!r}")
    parts = []
    for p in r.split("/"):
        if p in ("", "."):
            continue
        if p == "..":
            raise PathError(f"'..' rejected: {rel!r}")
        parts.append(p)
    if not parts:
        raise PathError("empty path")
    return "/".join(parts)
def _join(base, rel):
    p = os.path.normpath(os.path.join(base, rel))
    if p != base and not p.startswith(base + os.sep):
        raise PathError(f"path escapes {base}: {rel!r}")
    return p
def in_path (rel): return _join(IN_DIR,  norm_rel(rel))
def enc_path(rel): return _join(ENC_DIR, norm_rel(rel) + HUF_EXT)
def dec_path(rel): return _join(DEC_DIR, norm_rel(rel))
def rel_from_enc(name):
    """'multilingual/x.xml.huf' -> 'multilingual/x.xml'"""
    r = norm_rel(name)
    return r[:-len(HUF_EXT)] if r.endswith(HUF_EXT) else r
def category_of(rel):
    r = norm_rel(rel)
    head = r.split("/")[0]
    return head if ("/" in r and head in CATEGORIES) else CUSTOM
def ensure_parent(path):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
def safe_name(name):
    """Sanitise an uploaded filename without destroying non-ASCII names
       (werkzeug's secure_filename would turn '日本語.txt' into '.txt')."""
    n = os.path.basename(str(name).replace("\\", "/"))
    n = unicodedata.normalize("NFC", n)
    n = re.sub(r"[\x00-\x1f\x7f/]", "_", n).strip(" ")
    while n.startswith("."):
        n = n[1:]
    return n[:180] or "unnamed"
def size(path):
    try:    return os.path.getsize(path)
    except OSError: return -1
def list_inputs():
    """Every file under in/, with its derived-artefact status."""
    ensure_tree()
    out = []
    for dirpath, dirnames, filenames in os.walk(IN_DIR):
        dirnames[:] = sorted(d for d in dirnames if not d.startswith("."))
        for fn in sorted(filenames):
            if fn.startswith(".") or fn == "README.md":
                continue
            full = os.path.join(dirpath, fn)
            rel  = os.path.relpath(full, IN_DIR).replace(os.sep, "/")
            nb   = size(full)
            eb   = size(enc_path(rel))
            db   = size(dec_path(rel))
            out.append({
                "rel": rel, "name": fn, "category": category_of(rel),
                "bytes": nb,
                "enc_bytes": eb if eb >= 0 else None,
                "dec_bytes": db if db >= 0 else None,
                "ratio": round(eb / nb, 4) if (eb >= 0 and nb > 0) else None,
                "encoded": eb >= 0, "decoded": db >= 0,
            })
    out.sort(key=lambda r: (CATEGORIES.index(r["category"])
                            if r["category"] in CATEGORIES else len(CATEGORIES),
                            r["rel"]))
    return out
def clean_out():
    n = 0
    for d in (ENC_DIR, DEC_DIR):
        if os.path.isdir(d):
            for e in os.listdir(d):
                p = os.path.join(d, e)
                shutil.rmtree(p, ignore_errors=True) if os.path.isdir(p) else os.remove(p)
                n += 1
    ensure_tree()
    return n
def report_dir(run_id):
    d = _join(REPORTS, norm_rel(run_id))
    os.makedirs(d, exist_ok=True)
    return d