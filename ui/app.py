#!/usr/bin/env python3
"""Flask UI.  All input selection starts from in/; all artefacts land in
   out/enc, out/dec (mirroring in/) or reports/."""
from flask import Flask, render_template, request, jsonify, send_file, abort
import json, os, sys, uuid
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import paths, tools, corpus  # noqa: E402
app = Flask(__name__)
app.secret_key = "huffman-dev-key"
app.config["MAX_CONTENT_LENGTH"] = 2 << 30
paths.ensure_tree()
def _err(msg, code=400): return jsonify(error=str(msg)), code
@app.route("/")
def index():
    return render_template("index.html")
@app.get("/api/env")
def api_env():
    e = tools.env_report()
    e["tiers"] = list(tools.TIERS)
    return jsonify(e)
# ── in/ browser + upload ────────────────────────────────────────────────
@app.get("/api/inputs")
def api_inputs():
    return jsonify(inputs=paths.list_inputs(), categories=list(paths.CATEGORIES))
@app.post("/api/upload")
def api_upload():
    f = request.files.get("file")
    if not f or not f.filename:
        return _err("No file")
    cat = request.form.get("category", "")
    if cat and cat not in paths.CATEGORIES:
        return _err(f"unknown category: {cat}")
    rel = (cat + "/" if cat else "") + paths.safe_name(f.filename)
    try:
        dst = paths.in_path(rel)
    except paths.PathError as e:
        return _err(e)
    paths.ensure_parent(dst)
    f.save(dst)
    return jsonify(rel=rel, bytes=paths.size(dst), inputs=paths.list_inputs())
@app.post("/api/import-huf")
def api_import_huf():
    """Bring an externally produced .huf into out/enc so it can be decoded.
       rel is derived by stripping .huf, so out/dec mirrors it as usual.
       in/<rel> may not exist — the UI will then say 'no reference input'."""
    f = request.files.get("file")
    if not f or not f.filename:
        return _err("No file")
    name = paths.safe_name(f.filename)
    if not name.endswith(paths.HUF_EXT):
        name += paths.HUF_EXT
    rel = paths.rel_from_enc(name)
    dst = paths.enc_path(rel)
    paths.ensure_parent(dst)
    f.save(dst)
    return jsonify(rel=rel, enc_bytes=paths.size(dst))
@app.post("/api/clean-out")
def api_clean_out():
    return jsonify(removed=paths.clean_out())
@app.post("/api/corpus")
def api_corpus():
    if request.form.get("fetch") == "1":
        fail = corpus.fetch(int(request.form.get("max_bytes", 8 << 20)),
                            force=request.form.get("force") == "1")
        return jsonify(fetch_failures=fail, inputs=paths.list_inputs())
    corpus.write_synthetic(force=request.form.get("force") == "1")
    return jsonify(inputs=paths.list_inputs())
# ── encode / decode ─────────────────────────────────────────────────────
@app.post("/api/encode")
def api_encode():
    try:
        rel = paths.norm_rel(request.form.get("input"))
        src, huf = paths.in_path(rel), paths.enc_path(rel)
    except paths.PathError as e:
        return _err(e)
    if not os.path.isfile(src):
        return _err(f"no such input: in/{rel}", 404)
    paths.ensure_parent(huf)
    jsn = os.path.join(paths.report_dir("dump"), paths.norm_rel(rel).replace("/", "_") + ".json")
    r = tools.run([tools.BINS["release"], "encode", src, huf,
                   "--alphabet", request.form.get("alphabet", "auto"),
                   "--limit", request.form.get("limit", "15"),
                   "--json", jsn, "--verbose"])
    if r["rc"]:
        return jsonify(error=r["stderr"] or "encode failed",
                       exit=tools.EXIT.get(r["rc"], r["rc"])), 500
    codes = json.load(open(jsn, encoding="utf-8")) if os.path.exists(jsn) else {}
    return jsonify(run=r, message=r["stderr"], codes=codes, rel=rel,
                   enc_rel=rel + paths.HUF_EXT,
                   sizes={"in": paths.size(src), "enc": paths.size(huf)},
                   download_url=f"/api/file/enc/{rel}{paths.HUF_EXT}")
@app.post("/api/decode")
def api_decode():
    """Keyed by the ORIGINAL input: reads out/enc/<rel>.huf, writes out/dec/<rel>."""
    try:
        rel = paths.rel_from_enc(request.form.get("input"))
        huf, dec, src = paths.enc_path(rel), paths.dec_path(rel), paths.in_path(rel)
    except paths.PathError as e:
        return _err(e)
    if not os.path.isfile(huf):
        return _err(f"not encoded yet: out/enc/{rel}{paths.HUF_EXT}", 404)
    paths.ensure_parent(dec)
    r = tools.run([tools.BINS["release"], "decode", huf, dec,
                   "--method", request.form.get("method", "lut"),
                   "--hwidth", request.form.get("hwidth", "0"), "--verbose"])
    if r["rc"]:
        return jsonify(error=r["stderr"] or "decode failed",
                       exit=tools.EXIT.get(r["rc"], r["rc"])), 500
    # external comparison, from the UI — never inside the coder
    d = tools.diff_files(src, dec) if os.path.isfile(src) else None
    return jsonify(run=r, message=r["stderr"], rel=rel, diff=d,
                   reference=os.path.isfile(src),
                   sizes={"enc": paths.size(huf), "dec": paths.size(dec)},
                   download_url=f"/api/file/dec/{rel}")
# ── benchmark ───────────────────────────────────────────────────────────
@app.post("/api/bench")
def api_bench():
    try:
        rel = paths.norm_rel(request.form.get("input"))
        src = paths.in_path(rel)
    except paths.PathError as e:
        return _err(e)
    if not os.path.isfile(src):
        return _err(f"no such input: in/{rel}", 404)
    r = tools.run([tools.BINS["release"], "bench", src,
                   "--reps", request.form.get("reps", "3"),
                   "--hwidth", request.form.get("hwidth", "0"),
                   "--alphabet", request.form.get("alphabet", "auto"),
                   "--limit", request.form.get("limit", "15")])
    try:
        return jsonify(run=r, bench=json.loads(r["stdout"]), rel=rel)
    except Exception:
        return jsonify(error=r["stderr"] or r["stdout"] or "bench failed"), 500
# ── verification matrix ─────────────────────────────────────────────────
@app.post("/api/verify")
def api_verify():
    rels = request.form.getlist("inputs")
    cats = request.form.getlist("categories")
    if not rels:
        rels = [r["rel"] for r in paths.list_inputs()
                if not cats or r["category"] in cats]
    if not rels:
        return _err("nothing selected (in/ empty? run `make corpus`)")
    res = tools.verify(rels, forced_tier=request.form.get("tier") or None,
                       workers=int(request.form.get("workers", "0")) or None)
    return jsonify(res)
# ── profiling ───────────────────────────────────────────────────────────
@app.post("/api/profile")
def api_profile():
    try:
        rel = paths.norm_rel(request.form.get("input"))
    except paths.PathError as e:
        return _err(e)
    if not os.path.isfile(paths.in_path(rel)):
        return _err(f"no such input: in/{rel}", 404)
    tool = request.form.get("tool", "cachegrind")
    run_id = f"{tool}-{uuid.uuid4().hex[:10]}"
    cache = {k: request.form.get(k) for k in ("I1", "D1", "LL") if request.form.get(k)}
    res = tools.profile(tool, run_id, rel,
                        op=request.form.get("op", "bench"),
                        reps=int(request.form.get("reps", "5")),
                        hwidth=int(request.form.get("hwidth", "0")),
                        alphabet=request.form.get("alphabet", "auto"),
                        limit=int(request.form.get("limit", "15")),
                        method=request.form.get("method", "lut"),
                        cache=cache or None,
                        branch_sim=request.form.get("branch_sim", "1") == "1")
    if "error" in res:
        return jsonify(res), 400
    res["run_id"] = run_id
    res["artifact_urls"] = {k: f"/api/report/{run_id}/{v}"
                            for k, v in res["artifacts"].items()}
    return jsonify(res)
# ── visualize ───────────────────────────────────────────────────────────
@app.post("/api/visualize")
def api_visualize():
    try:
        rel = paths.rel_from_enc(request.form.get("input"))
        huf = paths.enc_path(rel)
    except paths.PathError as e:
        return _err(e)
    if not os.path.isfile(huf):
        return _err(f"not encoded yet: out/enc/{rel}{paths.HUF_EXT}", 404)
    run_id = f"viz-{uuid.uuid4().hex[:10]}"
    vd = paths.report_dir(run_id)
    jsn = os.path.join(vd, "codes.json")
    tools.run([tools.BINS["release"], "dump", huf, "--json", jsn,
               "--hwidth", request.form.get("hwidth", "0")])
    tools.run(["python3", tools.VIZ, jsn, "-o", vd,
               "--hwidth", request.form.get("hwidth", "4")])
    resp = {"run_id": run_id, "rel": rel}
    for name, key in (("huffman_tables.html", "table_html"),
                      ("huffman_tree.dot", "tree_dot")):
        p = os.path.join(vd, name)
        if os.path.exists(p):
            resp[key] = open(p, encoding="utf-8", errors="replace").read()
    if os.path.exists(os.path.join(vd, "huffman_tree.png")):
        resp["tree_png_url"] = f"/api/report/{run_id}/huffman_tree.png"
    if os.path.exists(jsn):
        resp["codes"] = json.load(open(jsn, encoding="utf-8"))
    return jsonify(resp)
# ── downloads ───────────────────────────────────────────────────────────
_ROOTS = {"in": paths.in_path, "enc": lambda r: paths._join(paths.ENC_DIR, paths.norm_rel(r)),
          "dec": paths.dec_path}
@app.get("/api/file/<which>/<path:rel>")
def api_file(which, rel):
    if which not in _ROOTS:
        abort(404)
    try:
        p = _ROOTS[which](rel)
    except paths.PathError:
        abort(400)
    if not os.path.isfile(p):
        abort(404)
    return send_file(p, as_attachment=("download" in request.args))
@app.get("/api/report/<run_id>/<path:name>")
def api_report(run_id, name):
    try:
        p = paths._join(paths.report_dir(run_id), paths.norm_rel(name))
    except paths.PathError:
        abort(400)
    if not os.path.isfile(p):
        abort(404)
    return send_file(p, as_attachment=("download" in request.args))
if __name__ == "__main__":
    app.run(debug=True, port=5000)