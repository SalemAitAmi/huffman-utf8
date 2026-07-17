const $  = (s, r = document) => r.querySelector(s);
const $$ = (s, r = document) => [...r.querySelectorAll(s)];
const fmtInt  = n => (n ?? 0).toLocaleString();
const fmtPct  = n => (n ?? 0).toFixed(3) + '%';
const fmtB    = n => { const u = ['B','KiB','MiB','GiB']; let i = 0, v = n || 0;
                       while (v >= 1024 && i < 3) { v /= 1024; i++; } return v.toFixed(i?2:0)+' '+u[i]; };
const esc     = s => String(s).replace(/[&<>"]/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));
/* ── routing ──────────────────────────────────────────────────────────── */
function route() {
  const id = (location.hash || '#encode').slice(1);
  $$('.pane').forEach(p => p.classList.toggle('active', p.id === 'p-' + id));
  $$('.nav').forEach(a => a.classList.toggle('active', a.hash === '#' + id));
}
addEventListener('hashchange', route);
/* ── generic table with sort + filter + inline bars ───────────────────── */
function table(cols, rows, opts = {}) {
  const id = 't' + Math.random().toString(36).slice(2, 8);
  const barCol = opts.bar;
  const max = barCol ? Math.max(1, ...rows.map(r => +r[barCol] || 0)) : 0;
  const head = cols.map(c => `<th data-k="${c.k}">${esc(c.t)}</th>`).join('');
  const body = rows.map(r => '<tr>' + cols.map(c => {
    let v = r[c.k];
    if (c.f) v = c.f(v, r);
    let cell = (v === undefined || v === null) ? '' : v;
    if (c.k === barCol) {
      const w = (100 * (+r[barCol] || 0) / max).toFixed(1);
      cell = `<div class="bar"><i style="width:${w}%"></i><span>${cell}</span></div>`;
    }
    return `<td class="${c.cls || ''}">${cell}</td>`;
  }).join('') + '</tr>').join('');
  return `<div class="tblwrap" id="${id}">
    <input class="filter" placeholder="filter…">
    <table class="data"><thead><tr>${head}</tr></thead><tbody>${body}</tbody></table>
    <div class="meta">${rows.length} rows</div></div>`;
}
function wireTables(root) {
  $$('.tblwrap', root).forEach(w => {
    const tb = $('tbody', w);
    $('.filter', w).addEventListener('input', e => {
      const q = e.target.value.toLowerCase();
      $$('tr', tb).forEach(tr => tr.style.display = tr.textContent.toLowerCase().includes(q) ? '' : 'none');
    });
    $$('th', w).forEach((th, i) => th.addEventListener('click', () => {
      const dir = th.dataset.dir === 'asc' ? -1 : 1;
      $$('th', w).forEach(x => delete x.dataset.dir);
      th.dataset.dir = dir === 1 ? 'asc' : 'desc';
      [...tb.rows].sort((a, b) => {
        const x = a.cells[i].innerText.trim(), y = b.cells[i].innerText.trim();
        const nx = parseFloat(x.replace(/[, %]/g, '')), ny = parseFloat(y.replace(/[, %]/g, ''));
        return (isNaN(nx) || isNaN(ny)) ? dir * x.localeCompare(y) : dir * (nx - ny);
      }).forEach(r => tb.appendChild(r));
    }));
  });
}
const kpi = (label, value, sub = '', tone = '') =>
  `<div class="kpi ${tone}"><div class="k-l">${esc(label)}</div>
   <div class="k-v">${value}</div><div class="k-s">${esc(sub)}</div></div>`;
const details = (t, body) => `<details><summary>${esc(t)}</summary>${body}</details>`;
/* ── environment strip ────────────────────────────────────────────────── */
let ENV = {};
fetch('/api/env').then(r => r.json()).then(e => {
  ENV = e;
  $('#envstrip').innerHTML = Object.entries(e.binaries).map(([k, v]) =>
      `<span class="chip ${v ? 'ok' : 'bad'}">${k}</span>`).join('') +
    '<span class="sep"></span>' +
    Object.entries(e.tools).filter(([k]) => k !== 'python3')
      .map(([k, v]) => `<span class="chip ${v ? 'ok' : 'off'}">${k}</span>`).join('');
  $('#casebox').innerHTML = '<legend>Corpus cases</legend>' + e.corpus.map(c =>
      `<label class="chk"><input type="checkbox" name="cases" value="${c}" checked>${c}</label>`).join('');
  $$('.casesel').forEach(s => s.innerHTML = '<option value="">—</option>' +
      e.corpus.map(c => `<option>${c}</option>`).join(''));
  route();
});
/* ── form plumbing ────────────────────────────────────────────────────── */
function wire(fid, url, rid, render) {
  $(fid).addEventListener('submit', async e => {
    e.preventDefault();
    const out = $(rid);
    out.innerHTML = '<div class="spin">working…</div>';
    try {
      const r = await fetch(url, { method: 'POST', body: new FormData(e.target) });
      const j = await r.json();
      if (j.error) { out.innerHTML = `<pre class="err">${esc(j.error)}</pre>`; return; }
      out.innerHTML = render(j);
      wireTables(out);
    } catch (ex) { out.innerHTML = `<pre class="err">${esc(ex)}</pre>`; }
  });
}
/* ── renderers ────────────────────────────────────────────────────────── */
wire('#f-encode', '/api/encode', '#r-encode', j => {
  const L = j.codes?.lut || {};
  return `<div class="kpis">
    ${kpi('Input',  fmtB(j.sizes.in))}
    ${kpi('Output', fmtB(j.sizes.out), ((100*j.sizes.out/Math.max(1,j.sizes.in)).toFixed(2))+'%')}
    ${kpi('Alphabet', j.codes?.alphabet ?? '—', (j.codes?.num_symbols ?? 0) + ' symbols')}
    ${kpi('Strategy', j.codes?.strategy ?? '—', 'hw=' + (j.codes?.hwidth ?? '-') + ' L=' + (j.codes?.max_len ?? '-'))}
    ${kpi('LUT bytes', fmtB(L.bytes||0), (L.ext_tables||0)+' sub-tables, '+(L.slow_prefixes||0)+' slow')}
    ${kpi('P(ext)', fmtPct(100*(L.p_ext||0)), 'P(slow) '+fmtPct(100*(L.p_slow||0)))}</div>
    <pre>${esc(j.message)}</pre>
    <a class="dl" href="${j.download_url}?download=1">⬇ .huf</a>
    ${details('Symbol table (' + (j.codes?.symbols?.length||0) + ')',
      table([{k:'index',t:'#'},{k:'codepoint',t:'U+',f:v=>'U+'+v.toString(16).toUpperCase().padStart(4,'0')},
             {k:'char',t:'char'},{k:'utf8',t:'utf‑8'},{k:'length',t:'len'},{k:'code',t:'code (MSB)',cls:'mono'}],
            j.codes?.symbols || []))}`;
});
wire('#f-decode', '/api/decode', '#r-decode', j =>
  `<pre>${esc(j.message)}</pre><a class="dl" href="${j.download_url}?download=1">⬇ output</a>`);
wire('#f-bench', '/api/bench', '#r-bench', j => {
  const b = j.bench;
  const tone = x => x === Math.max(b.decode_lut_MBps, b.decode_canon_MBps, b.decode_bitwise_MBps) ? 'good' : '';
  return `<div class="kpis">
    ${kpi('Ratio', (100*b.ratio).toFixed(2)+'%', fmtB(b.orig_bytes)+' → '+fmtB(b.comp_bytes))}
    ${kpi('Alphabet', b.alphabet, b.nsym+' symbols, L='+b.max_len)}
    ${kpi('Strategy', b.strategy, 'hw='+b.hwidth)}
    ${kpi('Encode', b.encode_MBps.toFixed(1)+' MB/s', (1e3*b.encode_sec).toFixed(2)+' ms')}
    ${kpi('Decode LUT', b.decode_lut_MBps.toFixed(1)+' MB/s', (1e3*b.decode_lut_sec).toFixed(2)+' ms', tone(b.decode_lut_MBps))}
    ${kpi('Decode canon', b.decode_canon_MBps.toFixed(1)+' MB/s', (1e3*b.decode_canon_sec).toFixed(2)+' ms', tone(b.decode_canon_MBps))}
    ${kpi('Decode bitwise', b.decode_bitwise_MBps.toFixed(1)+' MB/s', (1e3*b.decode_bitwise_sec).toFixed(2)+' ms', tone(b.decode_bitwise_MBps))}
    ${kpi('Static mem', fmtB(b.static_bytes), 'LUT + tree, .bss')}</div>`;
});
wire('#f-verify', '/api/verify', '#r-verify', j => {
  const bad = j.failures > 0;
  const rows = j.rows.map(r => ({ ...r,
    status: `<span class="chip ${r.ok ? 'ok' : 'bad'}">${r.ok ? 'PASS' : 'FAIL'}</span>` }));
  return `<div class="kpis">
    ${kpi('Total', fmtInt(j.total))}
    ${kpi('Passed', fmtInt(j.passed), '', 'good')}
    ${kpi('Failed', fmtInt(j.failures), '', bad ? 'bad' : 'good')}</div>
    ${table([{k:'status',t:'result'},{k:'case',t:'case'},{k:'alphabet',t:'alpha'},
             {k:'limit',t:'L'},{k:'hwidth',t:'hw'},{k:'method',t:'decoder'},
             {k:'orig',t:'orig',f:v=>v==null?'':fmtInt(v)},{k:'comp',t:'.huf',f:v=>v==null?'':fmtInt(v)},
             {k:'ratio',t:'ratio',f:v=>v?(100*v).toFixed(1)+'%':''},
             {k:'dec_ms',t:'dec ms'},
             {k:'detail',t:'detail',f:v=>v?`<code class="small">${esc(String(v).slice(0,160))}</code>`:''}],
            rows)}`;
});
wire('#f-profile', '/api/profile', '#r-profile', j => {
  const p = j.parsed, art = Object.entries(j.artifact_urls || {})
    .map(([n, u]) => `<a class="dl" href="${u}?download=1">⬇ ${esc(n)}</a>`).join(' ');
  let h = `<div class="cmd">$ ${esc((j.run.cmd || []).join(' '))}  <span class="chip ${j.run.rc?'bad':'ok'}">rc=${j.run.rc}</span> <span class="chip">${j.run.sec}s</span></div>`;
  if (j.kind === 'cachegrind' || j.kind === 'callgrind') {
    const d = p.derived || {}, s = p.summary || {};
    h += `<div class="kpis">
      ${kpi('Instructions (Ir)', fmtInt(d.Ir))}
      ${kpi('Est. cycles', fmtInt(d.est_cycles), 'Ir + 10·L1 + 100·LL')}
      ${kpi('I1 miss', fmtPct(d.I1_miss_pct), 'LLi ' + fmtPct(d.LLi_miss_pct), d.I1_miss_pct>1?'warn':'good')}
      ${kpi('D1 miss', fmtPct(d.D1_miss_pct), fmtInt(d.D_refs) + ' refs', d.D1_miss_pct>5?'warn':'good')}
      ${kpi('LL miss', fmtPct(d.LL_miss_pct), '', d.LL_miss_pct>0.5?'warn':'good')}
      ${kpi('Mispredict', fmtPct(d.mispredict_pct), fmtInt(d.branches)+' branches', d.mispredict_pct>2?'warn':'good')}
    </div>
    <h3>Per‑function (self cost)</h3>
    ${table((p.events||[]).slice(0,9).map(e=>({k:e,t:e,f:fmtInt}))
            .concat([{k:'fn',t:'function'},{k:'file',t:'file'}])
            .sort((a,b)=>a.k==='fn'?-1:b.k==='fn'?1:0),
           p.functions || [], { bar: 'Ir' })}
    <h3>Event totals</h3>${table([{k:'event',t:'event'},{k:'count',t:'count',f:fmtInt}],
      Object.entries(s).map(([event,count])=>({event,count})), {bar:'count'})}`;
  } else if (j.kind === 'gprof') {
    h += `<div class="kpis">${kpi('Total self time', (p.total_self_s||0).toFixed(4)+' s')}
      ${kpi('Functions sampled', fmtInt((p.flat||[]).length), p.note || '', p.note ? 'warn':'')}</div>
      ${table([{k:'pct',t:'%',f:v=>v.toFixed(2)},{k:'self_s',t:'self s',f:v=>v.toFixed(4)},
               {k:'cumulative_s',t:'cum s',f:v=>v.toFixed(4)},
               {k:'calls',t:'calls',f:v=>v==null?'':fmtInt(v)},
               {k:'self_ms_call',t:'self ms/call',f:v=>v==null?'':v.toFixed(4)},
               {k:'fn',t:'function'}], p.flat || [], {bar:'pct'})}`;
  } else if (j.kind === 'massif') {
    h += `<div class="kpis">${kpi('Peak heap', fmtB(p.peak_heap_B), 'static LUTs live in .bss', 'good')}
      ${kpi('Snapshots', fmtInt((p.snapshots||[]).length))}</div>
      ${table([{k:'snapshot',t:'#'},{k:'mem_heap_B',t:'heap',f:fmtB},
               {k:'mem_heap_extra_B',t:'extra',f:fmtB},{k:'mem_stacks_B',t:'stack',f:fmtB}],
              p.snapshots || [], {bar:'mem_heap_B'})}`;
  } else if (j.kind === 'memcheck') {
    h += `<div class="kpis">
      ${kpi('Errors', fmtInt(p.errors), fmtInt(p.contexts)+' contexts', p.errors?'bad':'good')}
      ${kpi('Definitely lost', fmtB(p.definitely_lost), '', p.definitely_lost?'bad':'good')}
      ${kpi('Still reachable', fmtB(p.still_reachable))}
      ${kpi('Allocations', fmtInt(p.allocs), fmtInt(p.frees)+' frees, '+fmtB(p.bytes_allocated))}</div>`;
  }
  h += `<div class="arts">${art}</div>`;
  if (p.raw) h += details('Raw report', `<pre class="raw">${esc(p.raw)}</pre>`);
  return h;
});
wire('#f-viz', '/api/visualize', '#r-viz', j => {
  let h = '';
  if (j.tree_png_url) h += `<img class="tree" src="${j.tree_png_url}">`;
  if (j.table_html)   h += `<div class="frame">${j.table_html}</div>`;
  if (j.tree_dot)     h += details('DOT source', `<pre class="raw">${esc(j.tree_dot)}</pre>`);
  return h || '<p>Nothing produced (is graphviz installed?)</p>';
});