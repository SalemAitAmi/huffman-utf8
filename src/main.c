#include "huffman.h"
#if defined(__unix__) || defined(__APPLE__)
  #include <time.h>
  static double now_sec(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts);
                               return ts.tv_sec + ts.tv_nsec*1e-9; }
#elif defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
  static double now_sec(void){ LARGE_INTEGER f,c; QueryPerformanceFrequency(&f);
                               QueryPerformanceCounter(&c); return (double)c.QuadPart/(double)f.QuadPart; }
#else
  #include <time.h>
  static double now_sec(void){ return (double)clock()/CLOCKS_PER_SEC; }
#endif

static void usage(const char *p)
{
    fprintf(stderr,
      "Usage:\n"
      "  %s encode <in> <out>  [opts]\n"
      "  %s decode <in> <out>  [opts]\n"
      "  %s bench  <in>        [opts]      (prints JSON on stdout)\n"
      "  %s dump   <in.huf>    [--json F]  (codes + LUT plan, JSON)\n"
      "  %s info   <in.huf>\n"
      "\nOptions:\n"
      "  --alphabet auto|byte|utf8   symbol catalogue       (default auto)\n"
      "  --limit   N                 max code length 12..%d (default %d; 0 = %d)\n"
      "  --hwidth  N                 LUT root width 1..%d   (default: header hint)\n"
      "  --method  lut|bitwise|canon decoder                (default lut)\n"
      "  --window  N                 I/O window bytes       (default %u)\n"
      "  --reps    N                 bench repetitions      (default 1)\n"
      "  --json    FILE              write JSON\n"
      "  --verbose\n"
      "\nExit: 0 ok  1 usage  2 io  3 mem  4 format  5 arg  6 alphabet-overflow\n",
      p,p,p,p,p, HUFF_MAX_CODE_LEN, HUFF_DEFAULT_LIMIT, HUFF_MAX_CODE_LEN,
      HUFF_MAX_HWIDTH, HUFF_DEFAULT_WINSZ);
}

/*  Distinct exit codes so the harness can tell an expected
 *  alphabet-overflow from a real regression without scraping stderr.   */
static int exit_code(int rc)
{
    switch (rc) {
        case HUFF_OK:        return 0;
        case HUFF_ERR_IO:    return 2;
        case HUFF_ERR_MEM:   return 3;
        case HUFF_ERR_FMT:   return 4;
        case HUFF_ERR_ARG:   return 5;
        case HUFF_ERR_ALPHA: return 6;
        default:             return 1;   /* 1 = usage */
    }
}
/* ── JSON helpers ─────────────────────────────────────────────────────── */
static void json_cp(FILE *f, uint32_t cp)
{
    if (cp >= HUFF_CP_ESCAPE) { fprintf(f, "<0x%02X>", (unsigned)(cp - HUFF_CP_ESCAPE)); return; }
    if (cp == '"')  { fputs("\\\"", f); return; }
    if (cp == '\\') { fputs("\\\\", f); return; }
    if (cp < 0x20u || cp == 0x7Fu) { fprintf(f, "\\u%04X", cp); return; }
    uint8_t b[4]; int n = huff_utf8_encode(cp, b);
    fwrite(b, 1, (size_t)n, f);
}
static int do_dump(const char *huf, const huff_cfg_t *cfg)
{
    FILE *fin = fopen(huf, "rb");
    if (!fin) { perror(huf); return 1; }
    huff_hdr_t *h = huff_hdr_scratch();
    int rc = huff_read_header(fin, h);
    fclose(fin);
    if (rc) { fprintf(stderr, "dump: bad header\n"); return 1; }
    static huff_code_t codes[HUFF_MAX_SYMBOLS];
    huff_gen_canonical(h->len, h->nsym, codes);

    int stored = (h->flags & HUFF_F_STORED) != 0;

    huff_lut_t *L = huff_lut_instance();
    int hw = cfg->hwidth ? cfg->hwidth : h->hw_hint;
    if (h->nsym) huff_lut_build(L, h->len, codes, h->nsym, hw, cfg->method == HUFF_M_CANON);
    else         memset(L, 0, sizeof *L);

    FILE *o = cfg->json_path ? fopen(cfg->json_path, "w") : stdout;
    if (!o) { perror(cfg->json_path); return 1; }
    fprintf(o, "{\n  \"version\": %u,\n  \"stored\": %s,\n  \"alphabet\": \"%s\",\n",
            h->version, stored ? "true" : "false",
            stored ? "stored" : ((h->flags & HUFF_F_UTF8) ? "utf8" : "byte"));
    fprintf(o, "  \"strategy\": \"%s\",\n  \"hwidth\": %d,\n  \"max_len\": %u,\n",
            stored ? "stored" : huff_strategy_name(L->strategy), L->hw, h->maxlen);
    fprintf(o, "  \"original_bytes\": %llu,\n  \"symbol_count\": %llu,\n"
               "  \"compressed_bits\": %llu,\n  \"num_symbols\": %u,\n",
            (unsigned long long)h->orig_bytes, (unsigned long long)h->n_symbols,
            (unsigned long long)h->comp_bits, h->nsym);
    fprintf(o, "  \"lut\": {\"primary_entries\": %u, \"ext_tables\": %u, "
               "\"ext_entries\": %u, \"slow_prefixes\": %u, \"bytes\": %zu, "
               "\"static_bytes\": %zu, \"p_ext\": %.6f, \"p_slow\": %.6f},\n",
            1u << L->hw, L->n_ext, L->ext_used, L->n_slow, L->bytes,
            huff_lut_static_bytes() + huff_tree_static_bytes(), L->p_ext, L->p_slow);
    fprintf(o, "  \"symbols\": [\n");
    for (int i = 0; i < h->nsym; i++) {
        char cs[HUFF_MAX_CODE_LEN + 1];
        uint32_t msb = huff_bit_reverse(codes[i].bits, codes[i].len);
        for (int j = codes[i].len - 1; j >= 0; j--)
            cs[codes[i].len - 1 - j] = ((msb >> j) & 1u) ? '1' : '0';
        cs[codes[i].len] = 0;
        fprintf(o, "    {\"index\": %d, \"codepoint\": %u, \"char\": \"", i, h->cp[i]);
        json_cp(o, h->cp[i]);
        fprintf(o, "\", \"utf8\": \"");
        { uint8_t b[4]; int n = huff_utf8_encode(h->cp[i], b);
          for (int k = 0; k < n; k++) fprintf(o, "%s%02x", k ? " " : "", b[k]); }
        fprintf(o, "\", \"length\": %u, \"code\": \"%s\"}%s\n",
                codes[i].len, cs, (i + 1 < h->nsym) ? "," : "");
    }
    fprintf(o, "  ]\n}\n");
    if (cfg->json_path) fclose(o);
    return 0;
}
static int do_info(const char *huf)
{
    FILE *f = fopen(huf, "rb");
    if (!f) { perror(huf); return 1; }
    huff_hdr_t *h = huff_hdr_scratch();
    int rc = huff_read_header(f, h);
    fclose(f);

    const char *al = (h->flags & HUFF_F_STORED) ? "stored"
                   : ((h->flags & HUFF_F_UTF8)  ? "utf8" : "byte");
    const char *st = (h->flags & HUFF_F_STORED) ? "stored"
                   : huff_strategy_name(h->strategy);

    if (rc) return 1;
    printf("alphabet    : %s\n", al);
    printf("strategy    : %s (hw hint %u)\n", st, h->hw_hint);
    printf("symbols     : %u unique / %llu emitted\n", h->nsym, (unsigned long long)h->n_symbols);
    printf("max code len: %u\n", h->maxlen);
    printf("original    : %llu bytes\n", (unsigned long long)h->orig_bytes);
    printf("payload     : %llu bits\n", (unsigned long long)h->comp_bits);
    printf("static mem  : %zu B (lut) + %zu B (tree)\n",
           huff_lut_static_bytes(), huff_tree_static_bytes());
    return 0;
}
/* ── Benchmark: emits JSON on stdout ──────────────────────────────────── */
static long fsize(const char *p){ FILE*f=fopen(p,"rb"); if(!f) return -1;
                                  fseek(f,0,SEEK_END); long n=ftell(f); fclose(f); return n; }
static int do_bench(const char *in, huff_cfg_t *cfg, int reps)
{
    char huf[600], d1[600], d2[600], d3[600];
    snprintf(huf,sizeof huf,"%s.bench.huf", in);
    snprintf(d1, sizeof d1, "%s.bench.lut", in);
    snprintf(d2, sizeof d2, "%s.bench.bw",  in);
    snprintf(d3, sizeof d3, "%s.bench.cn",  in);
    double te=0, tl=0, tb=0, tc=0, t0;
    for (int r = 0; r < reps; r++) {
        t0 = now_sec(); if (huff_encode(in, huf, cfg))        return 1; te += now_sec()-t0;
        t0 = now_sec(); if (huff_decode_lut(huf, d1, cfg))    return 1; tl += now_sec()-t0;
        t0 = now_sec(); if (huff_decode_bitwise(huf, d2, cfg))return 1; tb += now_sec()-t0;
        t0 = now_sec(); if (huff_decode_canon(huf, d3, cfg))  return 1; tc += now_sec()-t0;
    }
    te/=reps; tl/=reps; tb/=reps; tc/=reps;
    FILE *f = fopen(huf, "rb");
    huff_hdr_t *h = huff_hdr_scratch();
    huff_read_header(f, h);
    fclose(f);
    long comp = fsize(huf);
    double mb = (double)h->orig_bytes / (1024.0*1024.0);
    const char *al = (h->flags & HUFF_F_STORED) ? "stored"
                   : ((h->flags & HUFF_F_UTF8)  ? "utf8" : "byte");
    const char *st = (h->flags & HUFF_F_STORED) ? "stored"
                   : huff_strategy_name(h->strategy);
    printf("{\"orig_bytes\":%llu,\"comp_bytes\":%ld,\"ratio\":%.4f,"
           "\"alphabet\":\"%s\",\"strategy\":\"%s\",\"hwidth\":%u,\"max_len\":%u,"
           "\"nsym\":%u,\"reps\":%d,"
           "\"encode_sec\":%.6f,\"decode_lut_sec\":%.6f,"
           "\"decode_bitwise_sec\":%.6f,\"decode_canon_sec\":%.6f,"
           "\"encode_MBps\":%.2f,\"decode_lut_MBps\":%.2f,"
           "\"decode_bitwise_MBps\":%.2f,\"decode_canon_MBps\":%.2f,"
           "\"static_bytes\":%zu}\n",
           (unsigned long long)h->orig_bytes, comp,
           h->orig_bytes ? (double)comp/(double)h->orig_bytes : 0.0,
           al, st,
           h->hw_hint, h->maxlen, h->nsym, reps,
           te, tl, tb, tc,
           te>0?mb/te:0, tl>0?mb/tl:0, tb>0?mb/tb:0, tc>0?mb/tc:0,
           huff_lut_static_bytes() + huff_tree_static_bytes());
    remove(huf); remove(d1); remove(d2); remove(d3);
    return 0;
}
/* ── CLI ──────────────────────────────────────────────────────────────── */
int main(int argc, char **argv)
{
    if (argc < 3) { usage(argv[0]); return 1; }
    const char *cmd  = argv[1];
    const char *arg1 = argv[2];
    const char *arg2 = (argc > 3 && argv[3][0] != '-') ? argv[3] : NULL;
    huff_cfg_t cfg;
    cfg.hwidth = 0; cfg.limit = HUFF_DEFAULT_LIMIT;
    cfg.alphabet = HUFF_ALPHA_AUTO; cfg.method = HUFF_M_LUT;
    cfg.winsz = HUFF_DEFAULT_WINSZ; cfg.verbose = 0; cfg.json_path = NULL;
    int reps = 1;
    for (int i = arg2 ? 4 : 3; i < argc; i++) {
        if (!strcmp(argv[i], "--hwidth") && i+1 < argc) {
            cfg.hwidth = atoi(argv[++i]);
            if (cfg.hwidth && cfg.hwidth < HUFF_MIN_HWIDTH) cfg.hwidth = HUFF_MIN_HWIDTH;
            if (cfg.hwidth > HUFF_MAX_HWIDTH) cfg.hwidth = HUFF_MAX_HWIDTH;
        } else if (!strcmp(argv[i], "--limit") && i+1 < argc) {
            cfg.limit = atoi(argv[++i]);
            if (cfg.limit <= 0 || cfg.limit > HUFF_MAX_CODE_LEN) cfg.limit = HUFF_MAX_CODE_LEN;
        } else if (!strcmp(argv[i], "--window") && i+1 < argc) {
            cfg.winsz = (size_t)atol(argv[++i]);
            if (cfg.winsz < 1024) cfg.winsz = 1024;
        } else if (!strcmp(argv[i], "--reps") && i+1 < argc) {
            reps = atoi(argv[++i]); if (reps < 1) reps = 1;
        } else if (!strcmp(argv[i], "--alphabet") && i+1 < argc) {
            const char *a = argv[++i];
            cfg.alphabet = !strcmp(a,"byte") ? HUFF_ALPHA_BYTE :
                           !strcmp(a,"utf8") ? HUFF_ALPHA_UTF8 : HUFF_ALPHA_AUTO;
        } else if (!strcmp(argv[i], "--method") && i+1 < argc) {
            const char *m = argv[++i];
            cfg.method = !strcmp(m,"bitwise") ? HUFF_M_BITWISE :
                         !strcmp(m,"canon")   ? HUFF_M_CANON   : HUFF_M_LUT;
        } else if (!strcmp(argv[i], "--json") && i+1 < argc) {
            cfg.json_path = argv[++i];
        } else if (!strcmp(argv[i], "--verbose")) {
            cfg.verbose = 1;
        }
    }
    if (!strcmp(cmd, "encode")) {
        if (!arg2) { usage(argv[0]); return 1; }
        int rc = huff_encode(arg1, arg2, &cfg);
        if (!rc && cfg.json_path) { huff_cfg_t d = cfg; d.hwidth = 0; do_dump(arg2, &d); }
        return exit_code(rc);
    }
    if (!strcmp(cmd, "decode")) {
        if (!arg2) { usage(argv[0]); return 1; }
        return exit_code(huff_decode(arg1, arg2, &cfg));
    }
    if (!strcmp(cmd, "bench")) return do_bench(arg1, &cfg, reps);
    if (!strcmp(cmd, "dump"))  return do_dump(arg1, &cfg);
    if (!strcmp(cmd, "info"))  return do_info(arg1);
    usage(argv[0]);
    return 1;
}