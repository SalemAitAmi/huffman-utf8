#!/usr/bin/env python3
"""Flask UI: encode / decode / verify (external diff) / benchmark /
   profile (automated cachegrind + gprof + callgrind + massif + memcheck)."""
from flask import Flask, render_template, request, jsonify, send_file, abort
import json, os, sys, tempfile, uuid
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tools  # noqa: E402
app = Flask(__name__)
app.secret_key = "huffman-dev-key"
_TMP = tempfile.mkdtemp(prefix="huffman_ui_")
RUNS = {}
def _newrun(kind):
    rid = f"{kind}-{uuid.uuid4().hex[:10]}"
    d = os.path.join(_TMP, rid)
    os.makedirs(d, exist_ok=True)
    RUNS[rid] = d
    return rid, d
def _save(f, d, name):
    p = os.path.join(d, name)
    f.save(p)
    return p
@app.route("/")
def index():
    return render_template("index.html")
@app.route("/api/env")
def api_env():
    e = tools.env_report()
    e["corpus"] = sorted(tools.corpus().keys())
    return jsonify(e)
# ── encode / decode ─────────────────────────────────────────────────────
@app.post("/api/encode")
def api_encode():
    f = request.files.get("file")
    if not f or not f.filename:
        return jsonify(error="No file"), 400
    rid, d = _newrun("enc")
    inp = _save(f, d, "input")
    out, jsn = os.path.join(d, "out.huf"), os.path.join(d, "codes.json")
    r = tools.run([tools.BINS["release"], "encode", inp, out,
                   "--alphabet", request.form.get("alphabet", "auto"),
                   "--limit", request.form.get("limit", "15"),
                   "--json", jsn, "--verbose"])
    if r["rc"]:
        return jsonify(error=r["stderr"] or "encode failed"), 500
    codes = json.load(open(jsn)) if os.path.exists(jsn) else {}
    return jsonify(run=r, message=r["stderr"], codes=codes, run_id=rid,
                   download_url=f"/api/artifact/{rid}/out.huf",
                   sizes={"in": tools.size(inp), "out": tools.size(out)})
@app.post("/api/decode")
def api_decode():
    f = request.files.get("file")
    if not f or not f.filename:
        return jsonify(error="No file"), 400
    rid, d = _newrun("dec")
    inp = _save(f, d, "in.huf")
    out = os.path.join(d, "out")
    r = tools.run([tools.BINS["release"], "decode", inp, out,
                   "--method", request.form.get("method", "lut"),
                   "--hwidth", request.form.get("hwidth", "0"), "--verbose"])
    if r["rc"]:
        return jsonify(error=r["stderr"] or "decode failed"), 500
    return jsonify(run=r, message=r["stderr"], run_id=rid,
                   download_url=f"/api/artifact/{rid}/out")
# ── benchmark ───────────────────────────────────────────────────────────
@app.post("/api/bench")
def api_bench():
    rid, d = _newrun("bench")
    inp = _resolve_input(d)
    if inp is None:
        return jsonify(error="No file or corpus case"), 400
    r = tools.run([tools.BINS["release"], "bench", inp,
                   "--reps", request.form.get("reps", "3"),
                   "--hwidth", request.form.get("hwidth", "0"),
                   "--alphabet", request.form.get("alphabet", "auto"),
                   "--limit", request.form.get("limit", "15")])
    try:
        data = json.loads(r["stdout"])
    except Exception:
        return jsonify(error=r["stderr"] or r["stdout"] or "bench failed"), 500
    return jsonify(run=r, bench=data)
def _resolve_input(d):
    f = request.files.get("file")
    if f and f.filename:
        return _save(f, d, "input")
    case = request.form.get("case")
    if case and case in tools.corpus():
        p = os.path.join(d, case)
        open(p, "wb").write(tools.corpus()[case])
        return p
    return None
# ── verification matrix (external diff — not inside the coder) ──────────
@app.post("/api/verify")
def api_verify():
    rid, d = _newrun("verify")
    cases = {}
    chosen = request.form.getlist("cases") or list(tools.corpus().keys())
    cdir = os.path.join(d, "corpus"); os.makedirs(cdir, exist_ok=True)
    allc = tools.corpus()
    for c in chosen:
        if c in allc:
            p = os.path.join(cdir, c)
            open(p, "wb").write(allc[c])
            cases[c] = p
    f = request.files.get("file")
    if f and f.filename:
        cases["uploaded:" + f.filename] = _save(f, cdir, "uploaded")
    res = tools.verify_matrix(
        os.path.join(d, "work"), cases,
        alphabets=request.form.getlist("alphabets") or None,
        hwidths=[int(x) for x in request.form.getlist("hwidths")] or None,
        methods=request.form.getlist("methods") or None,
        limits=[int(x) for x in request.form.getlist("limits")] or None)
    res["run_id"] = rid
    return jsonify(res)
# ── profiling ───────────────────────────────────────────────────────────
@app.post("/api/profile")
def api_profile():
    tool = request.form.get("tool", "cachegrind")
    rid, d = _newrun(tool)
    inp = _resolve_input(d)
    if inp is None:
        return jsonify(error="No file or corpus case"), 400
    cache = {k: request.form.get(k) for k in ("I1", "D1", "LL") if request.form.get(k)}
    res = tools.profile(
        tool, d, inp,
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
    res["run_id"] = rid
    res["artifact_urls"] = {k: f"/api/artifact/{rid}/{v}" for k, v in res["artifacts"].items()}
    return jsonify(res)
# ── visualize ───────────────────────────────────────────────────────────
@app.post("/api/visualize")
def api_visualize():
    f = request.files.get("file")
    if not f or not f.filename:
        return jsonify(error="No file"), 400
    rid, d = _newrun("viz")
    inp = _save(f, d, "in.huf")
    jsn, vd = os.path.join(d, "codes.json"), os.path.join(d, "out")
    os.makedirs(vd, exist_ok=True)
    tools.run([tools.BINS["release"], "dump", inp, "--json", jsn,
               "--hwidth", request.form.get("hwidth", "0")])
    tools.run(["python3", tools.VIZ, jsn, "-o", vd,
               "--hwidth", request.form.get("hwidth", "4")])
    resp = {"run_id": rid}
    for name, key in (("huffman_tables.html", "table_html"),
                      ("huffman_tree.dot", "tree_dot")):
        p = os.path.join(vd, name)
        if os.path.exists(p):
            resp[key] = open(p, errors="replace").read()
    if os.path.exists(os.path.join(vd, "huffman_tree.png")):
        resp["tree_png_url"] = f"/api/artifact/{rid}/out/huffman_tree.png"
    if os.path.exists(jsn):
        resp["codes"] = json.load(open(jsn))
    return jsonify(resp)
@app.get("/api/artifact/<run_id>/<path:name>")
def artifact(run_id, name):
    d = RUNS.get(run_id)
    if not d:
        abort(404)
    p = os.path.normpath(os.path.join(d, name))
    if not p.startswith(d) or not os.path.exists(p):
        abort(404)
    return send_file(p, as_attachment=("download" in request.args))
if __name__ == "__main__":
    app.run(debug=True, port=5000)